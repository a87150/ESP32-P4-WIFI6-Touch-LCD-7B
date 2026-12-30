#!/usr/bin/env python3
"""PC agent for the ESP32-P4 "System Monitor" and "AI Voice" apps.

One process serves both apps over HTTP, so the board only needs the PC's
address (for example ``http://192.168.1.10:8787``):

* ``GET  /monitor``             - live PC health snapshot (JSON)
* ``POST /v1/chat/completions`` - DeepSeek chat proxy; the real API key stays here
* ``POST /v1/tools/asr``        - local faster-whisper speech recognition
* ``POST /v1/tts``              - local Miku (GSV-TTS-Lite) or SAPI TTS (16 kHz WAV)
* ``GET  /``                    - status page with the exact URL to type on the board

Once the board has the shared PC address, the System Monitor polls
``/monitor``.

DeepSeek key (pick one):
    set DEEPSEEK_API_KEY=sk-...
    python pc_monitor_agent.py --api-key sk-...
    echo sk-... > deepseek_key.txt        (next to this script, git-ignored)

Local ASR (default; no cloud key needed for recognition):
    pip install faster-whisper
    python pc_monitor_agent.py --asr local
    # Default model path on Windows:
    # %LOCALAPPDATA%\\esp32-p4-ai\\faster-whisper-large-v3
    # Override with --asr-model or the ASR_MODEL environment variable.
    # Silent wake verification uses a fast English-only helper model
    # (small.en; --wake-asr-model / WAKE_ASR_MODEL, "same" reuses the main model).

Local Miku TTS (default when installed; SAPI is the fallback):
    pip install gsv-tts-lite
    # GSV-TTS-Lite base models: %LOCALAPPDATA%\\esp32-p4-ai\\gsv
    # Miku fine-tune:           %LOCALAPPDATA%\\esp32-p4-ai\\miku
    #   miku-e10.ckpt, miku_e10_s260.pth, miku_ref_cn.wav
    # The Chinese reference clip and Miku fine-tune stay outside the repo.
    # Use --tts sapi to force Windows SAPI, or --tts miku to require Miku.

CPU/GPU temperatures come from LibreHardwareMonitor when it is running:

    LibreHardwareMonitor.exe
      Options -> Remote Web Server -> Run   (default port 8085)

The agent polls http://127.0.0.1:8085/data.json and reports the CPU package /
die temperature (and the GPU core temperature when available). When
LibreHardwareMonitor is not running, Windows falls back to the ACPI thermal zone
(`Win32_PerfFormattedData_Counters_ThermalZoneInformation`), which is coarser
than the CPU package sensor but still gives a live CPU temperature.

Usage (Windows / Linux / macOS):
    pip install psutil
    python pc_monitor_agent.py
    python pc_monitor_agent.py --host 192.168.1.50
    python pc_monitor_agent.py --host 192.168.1.255 --interval 0.5
    python pc_monitor_agent.py --lhm-url http://127.0.0.1:8085/data.json
    python pc_monitor_agent.py --check-temps   # print the detected CPU/GPU temps and exit

GPU utilization uses `nvidia-smi` when available; otherwise `gpu_util` is -1
and the board shows "N/A" on the GPU gauge.
"""

from __future__ import annotations

import argparse
import html
import io
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import wave
import urllib.parse
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

# Whisper large-v3 occasionally writes Mandarin with Traditional characters
# ("今天幾號?"). The board's local command matcher and the product UI expect
# Simplified Chinese, so normalize the Chinese transcript before it leaves the
# PC agent. Japanese is deliberately excluded: converting kanji there would
# damage the Japanese reply. OpenCC is preferred; the fallback covers the
# common voice-assistant characters when the optional package is absent.
try:
    from opencc import OpenCC

    _T2S = OpenCC("t2s")
except Exception:
    _T2S = None

_T2S_FALLBACK = str.maketrans(
    "幾號點現在時間這什麼請幫嗎說聽開關聲樂視頻應電話網頁氣溫暫設還來過給對為與從會後發學體變個們會能預報瀏覽檔資夾該樣沒問題裡為",
    "几号点现在时间这什么请帮吗说听开关声乐视频应电话网页气温暂设还来过给对为与从会后发学体变个们会能预报浏览档资夹该样没问题里为",
)


def to_simplified_chinese(text: str) -> str:
    """Convert a Mandarin transcript/reply to Simplified Chinese."""
    if not text:
        return text
    if _T2S is not None:
        try:
            return _T2S.convert(text)
        except Exception:
            pass
    return text.translate(_T2S_FALLBACK)

try:
    import psutil
except ImportError:  # pragma: no cover - friendly hint for end users
    sys.exit("psutil is required: run `pip install psutil` and retry.")


def configure_stdio() -> None:
    """Keep logging Unicode-safe on Windows.

    Windows consoles default to the legacy ANSI code page (GBK on Chinese
    systems).  Whisper can legitimately return Japanese, Chinese or even a
    misdetected Korean sentence, and a single ``print()`` of that text used to
    raise ``UnicodeEncodeError``.  The exception was caught by the ASR handler
    and surfaced to the board as an HTTP 500 ("network failure"), even though
    recognition had succeeded.  UTF-8 with ``errors="replace"`` makes logging
    lossy at worst and never fails the request.
    """

    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")
        except (AttributeError, OSError, ValueError):
            pass


configure_stdio()


def add_cuda_dll_directories() -> None:
    """Make pip-installed CUDA/cuDNN DLLs visible to CTranslate2 on Windows."""
    if not hasattr(os, "add_dll_directory"):
        return
    try:
        import site

        roots = [Path(path) / "nvidia" for path in site.getsitepackages()]
        for name in ("cublas", "cudnn", "cuda_nvrtc"):
            for root in roots:
                bin_dir = root / name / "bin"
                if not bin_dir.is_dir():
                    continue
                os.add_dll_directory(str(bin_dir))
                os.environ["PATH"] = str(bin_dir) + os.pathsep + os.environ.get("PATH", "")
    except Exception:
        # The CPU int8 fallback in LocalASR still works without these DLLs.
        pass


add_cuda_dll_directories()


LHM_DEFAULT_URL = "http://127.0.0.1:8085/data.json"
DEFAULT_HTTP_PORT = 8787
# The board's DeepSeek client sends this fixed bearer token. Keep the default
# in sync with RELAY_API_KEY in ai_voice_app.cpp; an empty --relay-token
# disables the check for a trusted isolated LAN.
DEFAULT_RELAY_TOKEN = "local"
DEFAULT_DEEPSEEK_BASE = "https://api.deepseek.com"
DEFAULT_MODEL = "deepseek-flash"
DEFAULT_TTS_VOICE = "Microsoft Huihui Desktop"
DEFAULT_JA_TTS_VOICE = "Microsoft Haruka Desktop"
DEFAULT_EN_TTS_VOICE = "Microsoft Zira Desktop"
MAX_REQUEST_BYTES = 32 * 1024 * 1024
MAX_TTS_CHARS = 500
# The monitor polls nvidia-smi/PowerShell every few seconds. If the agent was
# started detached (no inherited console), every console-subsystem child would
# otherwise allocate a brand-new visible console window and flash on the
# desktop. CREATE_NO_WINDOW keeps those probes attached to a hidden console.
_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)


def default_asr_model() -> str:
    """Return the locally downloaded Whisper model, or a Hugging Face name."""
    override = os.environ.get("ASR_MODEL", "").strip()
    if override:
        return override
    local = os.path.join(
        os.environ.get("LOCALAPPDATA", ""), "esp32-p4-ai", "faster-whisper-large-v3"
    )
    if os.path.isdir(local):
        return local
    return "large-v3"


DEFAULT_ASR_MODEL = default_asr_model()


def default_wake_asr_model() -> str:
    """Return the local fast Whisper model used only to verify wake candidates.

    The board's local KWS already proved there is a wake-sized acoustic event;
    this second stage only needs to confirm the short English wake phrase.  A
    small English-only model verifies a clip in ~0.2-0.5 s on the GPU instead
    of ~0.8-1.0 s for large-v3, which is the largest remaining wake-latency win.
    Command transcription still uses the multilingual main model.
    """
    override = os.environ.get("WAKE_ASR_MODEL", "").strip()
    if override:
        return override
    local = os.path.join(
        os.environ.get("LOCALAPPDATA", ""), "esp32-p4-ai", "faster-whisper-small.en"
    )
    if os.path.isdir(local):
        return local
    try:
        cache_root = Path.home() / ".cache" / "huggingface" / "hub"
        snapshots = sorted(
            (cache_root / "models--Systran--faster-whisper-small.en" / "snapshots").glob(
                "*/model.bin"
            )
        )
        if snapshots:
            return str(snapshots[-1].parent)
    except OSError:
        pass
    return "small.en"


DEFAULT_WAKE_ASR_MODEL = default_wake_asr_model()
DEFAULT_MIKU_DIR = os.path.join(
    os.environ.get("LOCALAPPDATA", ""), "esp32-p4-ai", "miku"
)
DEFAULT_MIKU_REF = os.environ.get(
    "MIKU_REF", os.path.join(DEFAULT_MIKU_DIR, "miku_ref_cn.wav")
)
DEFAULT_MIKU_PROMPT = "你好，我是初音未来。很高兴见到你，今天也一起加油吧。"
DEFAULT_MIKU_MODELS = os.path.join(
    os.environ.get("LOCALAPPDATA", ""), "esp32-p4-ai", "gsv"
)
DEFAULT_MIKU_GPT = os.environ.get(
    "MIKU_GPT", os.path.join(DEFAULT_MIKU_DIR, "miku-e10.ckpt")
)
DEFAULT_MIKU_SOVITS = os.environ.get(
    "MIKU_SOVITS", os.path.join(DEFAULT_MIKU_DIR, "miku_e10_s260.pth")
)
MIKU_VOICE_NAME = "Miku (GSV-TTS-Lite fine-tune)"
MIKU_MAX_CHARS = 200
# A bad frontend reading can balloon into 30+ s of audio. Treat that as a
# failed synthesis and use the shorter SAPI fallback.
MIKU_MAX_AUDIO_SECONDS = 24.0

# Sensor names LibreHardwareMonitor uses for the CPU package/die temperature,
# ordered from "most representative" to "nice fallback".
CPU_TEMP_SCORES = {
    "cpu package": 100,
    "cpu (tctl/tdie)": 99,
    "core (tctl/tdie)": 98,
    "cpu cores": 95,
    "core average": 92,
    "core max": 90,
    "ccd1 (tdie)": 88,
    "ccd2 (tdie)": 87,
    "cpu": 85,
    "core #1": 80,
}

CPU_HINTS = ("cpu", "ryzen", "intel", "processor", "athlon", "threadripper")
GPU_HINTS = ("gpu", "nvidia", "radeon", "graphics", "arc", "video")
NOT_CPU_HINTS = ("gpu", "nvidia", "radeon", "graphics", "ssd", "nvme", "storage",
                 "hdd", "drive", "battery", "motherboard", "chipset", "vrm")

_NUMBER_RE = re.compile(r"-?\d+(?:[.,]\d+)?")


def parse_sensor_value(value) -> float | None:
    """Parse a LibreHardwareMonitor value such as "52.0 °C" into 52.0."""
    if value is None:
        return None
    if isinstance(value, (int, float)):
        return float(value)
    match = _NUMBER_RE.search(str(value))
    if not match:
        return None
    try:
        return float(match.group(0).replace(",", "."))
    except ValueError:
        return None


def iter_lhm_nodes(node, ancestors=()):
    """Yield (node, ancestor_texts) for LibreHardwareMonitor's data.json tree."""
    if not isinstance(node, dict):
        return
    yield node, ancestors
    text = str(node.get("Text") or "")
    children = node.get("Children") or []
    if isinstance(children, list):
        for child in children:
            yield from iter_lhm_nodes(child, ancestors + (text,))


class LibreHardwareMonitorReader:
    """Poll LibreHardwareMonitor's web server for CPU/GPU temperatures."""

    def __init__(self, url: str = LHM_DEFAULT_URL, min_interval: float = 1.5):
        self.url = url
        self.min_interval = max(min_interval, 0.5)
        self.cpu_temp: float | None = None
        self.gpu_temp: float | None = None
        self.available = False
        self._last_fetch = 0.0
        self._warned = False
        self.enabled = bool(url)

    def read(self) -> tuple[float | None, float | None]:
        if not self.enabled:
            return None, None
        now = time.monotonic()
        if now - self._last_fetch < self.min_interval:
            return self.cpu_temp, self.gpu_temp
        self._last_fetch = now

        try:
            with urllib.request.urlopen(self.url, timeout=1.5) as response:
                payload = response.read().decode("utf-8", "replace")
            tree = json.loads(payload)
        except Exception:
            # A local web server can answer with a broken status line, drop the
            # connection mid-header or return truncated JSON. None of that may
            # stop the sampler, so every failure degrades to "no reading".
            if not self._warned:
                print(
                    "\nLibreHardwareMonitor unreachable at "
                    f"{self.url}\n"
                    "  Start LibreHardwareMonitor and enable "
                    "Options -> Remote Web Server -> Run (port 8085).\n"
                    "  CPU falls back to the Windows ACPI thermal zone; GPU uses nvidia-smi.\n",
                    flush=True,
                )
                self._warned = True
            self.available = False
            self.cpu_temp = None
            self.gpu_temp = None
            return None, None

        self.available = True
        cpu_best: tuple[int, float] | None = None
        gpu_best: tuple[int, float] | None = None

        for node, ancestors in iter_lhm_nodes(tree):
            node_type = str(node.get("Type") or "")
            children = node.get("Children") or []
            text = str(node.get("Text") or "")
            if node_type != "Temperature" and not (
                not children and "°c" in str(node.get("Value") or "").lower()
            ):
                continue
            value = parse_sensor_value(node.get("Value"))
            if value is None or not (0.0 < value < 150.0):
                continue

            name = text.lower()
            path = " / ".join(ancestors).lower()

            if any(hint in path for hint in GPU_HINTS) or any(hint in name for hint in GPU_HINTS):
                score = 100 if ("core" in name or "gpu" in name) else 40
                if "hot spot" in name or "junction" in name:
                    score = 30
                if gpu_best is None or score > gpu_best[0]:
                    gpu_best = (score, value)
                continue

            if any(hint in path for hint in NOT_CPU_HINTS):
                continue

            score = CPU_TEMP_SCORES.get(name)
            if score is None:
                if not any(hint in path for hint in CPU_HINTS):
                    continue
                if "package" in name:
                    score = 70
                elif "core" in name:
                    score = 60
                else:
                    continue
            if cpu_best is None or score > cpu_best[0]:
                cpu_best = (score, value)

        self.cpu_temp = cpu_best[1] if cpu_best else None
        self.gpu_temp = gpu_best[1] if gpu_best else None
        return self.cpu_temp, self.gpu_temp


class WmiThermalReader:
    """Windows CPU temperature via the ACPI thermal zone (no extra packages).

    LibreHardwareMonitor is still preferred because it reports the real CPU
    package sensor, but this keeps a temperature on screen when it is not running.

    Several Windows builds only expose one of the sources, and the CIM/WMI calls
    can occasionally be slow on a busy machine, so the PowerShell probe tries the
    performance class, the raw performance counter and the ACPI WMI class in one
    process with a generous timeout.
    """

    QUERY = (
        "$ErrorActionPreference='SilentlyContinue';"
        "$v=$null;"
        "try{$v=(Get-CimInstance -ClassName Win32_PerfFormattedData_Counters_"
        "ThermalZoneInformation|Select-Object -First 1).HighPrecisionTemperature}catch{};"
        "if($null -eq $v){try{$v=(Get-Counter '\\Thermal Zone Information(*)\\High Precision "
        "Temperature' -ErrorAction Stop).CounterSamples[0].CookedValue}catch{}};"
        "if($null -eq $v){try{$v=(Get-CimInstance -Namespace root/wmi -ClassName "
        "MSAcpi_ThermalZoneTemperature|Select-Object -First 1).CurrentTemperature}catch{}};"
        "if($null -ne $v){[int][math]::Round($v)}"
    )

    TIMEOUT_S = 12.0

    def __init__(self, min_interval: float = 10.0):
        self.min_interval = min_interval
        self.last_read = 0.0
        self.last_value: float | None = None
        self.available = sys.platform.startswith("win")
        self.warned = False
        self.last_error: str | None = None

    def read(self) -> float | None:
        if not self.available:
            return None
        now = time.monotonic()
        # A failed probe backs off a bit longer so a stuck WMI service does not
        # stall the sampling loop every few seconds.
        interval = self.min_interval if self.last_value is not None else self.min_interval * 3.0
        if (now - self.last_read) < interval:
            return self.last_value
        self.last_read = now
        self.last_value = self._query()
        return self.last_value

    def _warn(self, reason: str) -> None:
        if self.warned:
            return
        self.warned = True
        self.last_error = reason
        print(f"CPU temperature: thermal zone query failed ({reason})")

    def _query(self) -> float | None:
        try:
            process = subprocess.run(
                ["powershell", "-NoProfile", "-NonInteractive", "-Command", self.QUERY],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                timeout=self.TIMEOUT_S,
                text=True,
                errors="replace",
                creationflags=_NO_WINDOW,
            )
        except subprocess.TimeoutExpired:
            self._warn(f"timeout after {self.TIMEOUT_S:.0f}s")
            return None
        except (OSError, subprocess.SubprocessError) as exc:
            self._warn(str(exc))
            return None

        text = (process.stdout or "").strip()
        if not text:
            detail = (process.stderr or "").strip().splitlines()
            self._warn(detail[0] if detail else "no data returned")
            return None
        try:
            raw = float(text.splitlines()[-1].strip())
        except ValueError:
            self._warn(f"unexpected output: {text.splitlines()[-1][:60]!r}")
            return None
        # The ACPI thermal zone is reported in tenths of a Kelvin.
        celsius = raw / 10.0 - 273.15
        if 20.0 < celsius < 120.0:
            return celsius
        return None


def read_psutil_temperature() -> float | None:
    """Linux fallback: coretemp / k10temp / acpitz via psutil."""
    sensors = getattr(psutil, "sensors_temperatures", None)
    if sensors is None:
        return None
    try:
        groups = sensors()
    except (OSError, RuntimeError, NotImplementedError):
        return None
    for group in ("coretemp", "k10temp", "zenpower", "acpitz"):
        for entry in groups.get(group, []) or []:
            label = (getattr(entry, "label", "") or "").lower()
            current = getattr(entry, "current", None)
            if current is None or not (0.0 < float(current) < 150.0):
                continue
            if "package" in label or "tdie" in label or group in ("acpitz", "k10temp"):
                return float(current)
    for entries in groups.values():
        for entry in entries or []:
            current = getattr(entry, "current", None)
            if current is not None and 0.0 < float(current) < 150.0:
                return float(current)
    return None


def read_gpu() -> tuple[float, float, float]:
    """Return (utilization %, memory used MB, memory total MB) or (-1, 0, 0)."""
    try:
        output = subprocess.check_output(
            [
                "nvidia-smi",
                "--query-gpu=utilization.gpu,memory.used,memory.total",
                "--format=csv,noheader,nounits",
            ],
            stderr=subprocess.DEVNULL,
            timeout=2,
            text=True,
            creationflags=_NO_WINDOW,
        )
    except (OSError, subprocess.SubprocessError):
        return -1.0, 0.0, 0.0

    first_line = output.strip().splitlines()[0] if output.strip() else ""
    parts = [part.strip() for part in first_line.split(",")]
    if len(parts) != 3:
        return -1.0, 0.0, 0.0
    try:
        return float(parts[0]), float(parts[1]), float(parts[2])
    except ValueError:
        return -1.0, 0.0, 0.0


def read_gpu_temp() -> float | None:
    """GPU temperature from the NVIDIA driver. Works without LibreHardwareMonitor."""
    try:
        output = subprocess.check_output(
            ["nvidia-smi", "--query-gpu=temperature.gpu", "--format=csv,noheader,nounits"],
            stderr=subprocess.DEVNULL,
            timeout=2,
            text=True,
            creationflags=_NO_WINDOW,
        )
    except (OSError, subprocess.SubprocessError):
        return None
    first_line = output.strip().splitlines()[0] if output.strip() else ""
    try:
        value = float(first_line.strip())
    except ValueError:
        return None
    return value if 0.0 < value < 150.0 else None


def read_disks(fallback: str) -> list[dict[str, float | str]]:
    """Return every fixed local volume with used/total bytes and percent."""
    volumes: list[dict[str, float | str]] = []
    seen: set[str] = set()
    try:
        partitions = psutil.disk_partitions(all=False)
    except OSError:
        partitions = []

    for part in partitions:
        mountpoint = part.mountpoint
        if not mountpoint or mountpoint in seen:
            continue
        try:
            usage = psutil.disk_usage(mountpoint)
        except (PermissionError, OSError):
            continue
        if usage.total <= 0:
            continue
        seen.add(mountpoint)
        volumes.append(
            {
                "name": mountpoint,
                "pct": float(usage.percent),
                "used": float(usage.used),
                "total": float(usage.total),
            }
        )

    if not volumes:
        usage = psutil.disk_usage(fallback)
        volumes.append(
            {
                "name": fallback,
                "pct": float(usage.percent),
                "used": float(usage.used),
                "total": float(usage.total),
            }
        )
    return volumes


def format_temp(value: float | None) -> str:
    return "  --" if value is None else f"{value:5.1f}"


def local_ipv4_addresses() -> list[str]:
    """Best-effort LAN addresses to print for the board's settings screen."""
    addresses: set[str] = set()
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            addresses.add(str(info[4][0]))
    except OSError:
        pass
    try:
        probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            probe.connect(("8.8.8.8", 80))
            addresses.add(probe.getsockname()[0])
        finally:
            probe.close()
    except OSError:
        pass
    return sorted(
        address for address in addresses
        if address and not address.startswith("127.") and address != "0.0.0.0"
    )


def resolve_api_key(args: argparse.Namespace) -> str:
    if args.api_key:
        return str(args.api_key).strip()
    env_key = os.environ.get("DEEPSEEK_API_KEY", "").strip()
    if env_key:
        return env_key
    key_file = Path(args.api_key_file) if args.api_key_file else Path(__file__).resolve().with_name(
        "deepseek_key.txt"
    )
    try:
        if key_file.is_file():
            return key_file.read_text(encoding="utf-8").strip()
    except OSError as exc:
        print(f"warning: cannot read API key file {key_file}: {exc}")
    return ""


def join_upstream(base_url: str, path: str) -> str:
    """Join a device path (/v1/...) with the configured upstream base URL."""
    base = base_url.rstrip("/")
    if base.endswith("/v1") and path.startswith("/v1/"):
        path = path[3:]
    return base + path


def extract_wav(body: bytes) -> bytes | None:
    """Pull a WAV out of a multipart/raw request, tolerating extra chunks.

    SAPI can emit an 18-byte ``fmt`` chunk, so the data chunk is not always at
    offset 36/40. Walk the RIFF chunks instead of assuming a 44-byte header.
    """
    start = body.find(b"RIFF")
    if start < 0 or len(body) < start + 12:
        return None
    if body[start + 8:start + 12] != b"WAVE":
        return None

    offset = start + 12
    while offset + 8 <= len(body):
        chunk_id = body[offset:offset + 4]
        chunk_size = int.from_bytes(body[offset + 4:offset + 8], "little")
        data_start = offset + 8
        if chunk_id == b"data":
            if chunk_size <= 0:
                return None
            end = data_start + chunk_size
            if end > len(body):
                return None
            return body[start:end]
        offset = data_start + chunk_size + (chunk_size & 1)
    return None


_WEATHER_CACHE: tuple[float, str, str] | None = None

_WEATHER_ZH = {
    "sunny": "晴",
    "clear": "晴",
    "partly cloudy": "局部多云",
    "cloudy": "多云",
    "overcast": "阴",
    "mist": "薄雾",
    "fog": "雾",
    "freezing fog": "冻雾",
    "patchy rain nearby": "局部有雨",
    "patchy snow nearby": "局部有雪",
    "light drizzle": "毛毛雨",
    "light rain": "小雨",
    "moderate rain": "中雨",
    "heavy rain": "大雨",
    "light snow": "小雪",
    "moderate snow": "中雪",
    "heavy snow": "大雪",
    "blizzard": "暴风雪",
    "thundery outbreaks nearby": "局部雷雨",
    "patchy light rain with thunder": "局部雷阵雨",
    "moderate or heavy rain with thunder": "雷阵雨",
    "smoke": "烟霾",
    "smoky haze": "烟霾",
    "haze": "霾",
    "patchy rain possible": "局部可能有雨",
    "patchy snow possible": "局部可能有雪",
    "patchy sleet possible": "局部可能有雨夹雪",
    "light rain shower": "小阵雨",
    "moderate or heavy rain shower": "中到大阵雨",
    "torrential rain shower": "暴雨",
    "light sleet": "小雨夹雪",
    "moderate or heavy sleet": "中到大雨夹雪",
    "patchy light snow": "局部小雪",
    "patchy moderate snow": "局部中雪",
    "patchy heavy snow": "局部大雪",
    "ice pellets": "冰粒",
    "light showers of ice pellets": "小冰粒",
    "moderate or heavy showers of ice pellets": "中到大冰粒",
    "patchy light snow with thunder": "局部雷雪",
    "moderate or heavy snow with thunder": "雷雪",
    "freezing drizzle": "冻毛毛雨",
    "heavy freezing drizzle": "强冻毛毛雨",
    "light freezing rain": "小冻雨",
    "moderate or heavy freezing rain": "中到大冻雨",
    "blowing snow": "风吹雪",
}


def _weather_zh(description: str) -> str:
    return _WEATHER_ZH.get(description.strip().lower(), description.strip())


def fetch_weather_text(location: str = "") -> str:
    """Return a short Chinese weather summary using wttr.in.

    A city can be supplied by the voice command (for example 上海). Otherwise
    WEATHER_LOCATION is used, falling back to Beijing because IP geolocation
    is often wrong when a VPN is active.
    """
    global _WEATHER_CACHE
    location = (location or os.environ.get("WEATHER_LOCATION") or "北京").strip()
    now = time.monotonic()
    if _WEATHER_CACHE is not None and now - _WEATHER_CACHE[0] < 300 and _WEATHER_CACHE[2] == location:
        return _WEATHER_CACHE[1]

    url = "https://wttr.in/" + urllib.parse.quote(location) + "?format=j1&lang=zh"
    request = urllib.request.Request(url, headers={"User-Agent": "esp32-p4-ai-voice/1.0"})
    with urllib.request.urlopen(request, timeout=10) as response:
        payload = json.loads(response.read().decode("utf-8", "replace"))
    current = (payload.get("current_condition") or [{}])[0]
    area = (payload.get("nearest_area") or [{}])[0]

    def first_value(items: object) -> str:
        if isinstance(items, list) and items and isinstance(items[0], dict):
            value = items[0].get("value")
            return str(value).strip() if value is not None else ""
        return ""

    resolved = location or first_value(area.get("areaName")) or first_value(area.get("region")) or "当前位置"
    description = _weather_zh(
        first_value(current.get("lang_zh")) or first_value(current.get("weatherDesc")) or "未知天气"
    )
    temperature = current.get("temp_C", "?")
    feels_like = current.get("FeelsLikeC", "?")
    humidity = current.get("humidity", "?")
    wind = current.get("windspeedKmph", "?")
    text = (
        f"{resolved}现在{description}，气温{temperature}°C，体感{feels_like}°C，"
        f"湿度{humidity}%，风速{wind}公里每小时。"
    )
    _WEATHER_CACHE = (now, text, location)
    return text


def synthesize_wav(text: str, voice: str = DEFAULT_TTS_VOICE) -> bytes:
    """Synthesize Chinese text to 16 kHz mono 16-bit WAV with Windows SAPI.

    The board only plays PCM, so the sample rate/channel layout is fixed here
    rather than relying on the installed voice's default output format.
    """
    text = text.strip()
    if not text:
        raise ValueError("empty TTS text")
    if len(text) > MAX_TTS_CHARS:
        text = text[:MAX_TTS_CHARS]
    if sys.platform != "win32":
        raise RuntimeError("Windows SAPI TTS is only available on Windows")

    powershell = shutil.which("powershell") or shutil.which("pwsh")
    if not powershell:
        raise RuntimeError("PowerShell is not available for Windows SAPI TTS")

    script = r"""param(
    [Parameter(Mandatory=$true)][string]$TextFile,
    [Parameter(Mandatory=$true)][string]$WavFile,
    [string]$Voice = ""
)
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Speech
$text = [System.IO.File]::ReadAllText($TextFile, [System.Text.Encoding]::UTF8)
if ([string]::IsNullOrWhiteSpace($text)) { throw "empty text" }
$synth = New-Object System.Speech.Synthesis.SpeechSynthesizer
try {
    if ($Voice -ne "") {
        try { $synth.SelectVoice($Voice) } catch { }
    }
    $format = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(16000, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, [System.Speech.AudioFormat.AudioChannel]::Mono)
    $synth.SetOutputToWaveFile($WavFile, $format)
    $synth.Speak($text)
} finally {
    $synth.Dispose()
}
"""

    with tempfile.TemporaryDirectory(prefix="esp32_tts_") as temp_dir:
        text_path = os.path.join(temp_dir, "text.txt")
        wav_path = os.path.join(temp_dir, "reply.wav")
        script_path = os.path.join(temp_dir, "tts.ps1")
        Path(text_path).write_text(text, encoding="utf-8")
        Path(script_path).write_text(script, encoding="utf-8")
        try:
            result = subprocess.run(
                [
                    powershell,
                    "-NoProfile",
                    "-NonInteractive",
                    "-ExecutionPolicy",
                    "Bypass",
                    "-File",
                    script_path,
                    "-TextFile",
                    text_path,
                    "-WavFile",
                    wav_path,
                    "-Voice",
                    voice or "",
                ],
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=30,
                creationflags=_NO_WINDOW,
            )
        except subprocess.TimeoutExpired as exc:
            raise RuntimeError("Windows SAPI TTS timed out") from exc
        if result.returncode != 0:
            detail = (result.stderr or result.stdout or "").strip()
            raise RuntimeError(f"Windows SAPI TTS failed: {detail[:300]}")
        wav = Path(wav_path).read_bytes()
        if len(wav) <= 44 or not wav.startswith(b"RIFF") or wav[8:12] != b"WAVE":
            raise RuntimeError("Windows SAPI TTS produced no audio")
        data_size = 0
        offset = 12
        while offset + 8 <= len(wav):
            chunk_id = wav[offset:offset + 4]
            chunk_size = int.from_bytes(wav[offset + 4:offset + 8], "little")
            if chunk_id == b"data":
                data_size = chunk_size
                break
            offset += 8 + chunk_size + (chunk_size & 1)
        if data_size <= 0:
            raise RuntimeError("Windows SAPI TTS produced no audio")
        return wav


# Whisper's forced-English wake decode is deterministic but still unstable on
# accented / quiet "Miku": the same real clip can come back as "Hi, Meekle.",
# "Hi, Miko.", "Hi Amigo", "Hi Miguel", etc. The local KWS has already found a
# strong acoustic wake, so only rewrite the *phonetic* second word here; do not
# use an initial prompt (that would let noise echo a fake "Hi Miku").
_WAKE_NEAR_RE = re.compile(r"\b(?:hi|hey|hai|high|hei)[,\s]+([A-Za-z]+)", re.IGNORECASE)
_WAKE_MIKU_SKELETONS = frozenset({"mk", "mkl", "mg", "mgl", "nk", "nkl"})
# Common names that collapse to the same consonant skeleton as "Miku" but are
# clearly not the wake phrase. Keep them rejected even on a phonetic false hit.
_WAKE_MIKU_HARD_NEGATIVES = frozenset({
    "mac", "mack", "mackey", "mic", "mick", "mickey", "mike",
    "nico", "nick", "nikki",
})


def _wake_miku_near_miss(word: str) -> bool:
    letters = re.sub(r"[^a-z]", "", word.lower())
    if len(letters) < 3:
        return False
    if letters in _WAKE_MIKU_HARD_NEGATIVES:
        return False
    letters = letters.translate(str.maketrans({"c": "k", "q": "k"}))
    skeleton = []
    for ch in letters:
        if ch in "aeiouy":
            continue
        if not skeleton or skeleton[-1] != ch:
            skeleton.append(ch)
    return "".join(skeleton) in _WAKE_MIKU_SKELETONS


def _normalize_wake_near_misses(text: str) -> str:
    def replace(match: re.Match[str]) -> str:
        return "Hi Miku" if _wake_miku_near_miss(match.group(1)) else match.group(0)

    return _WAKE_NEAR_RE.sub(replace, text)


class LocalASR:
    """Optional faster-whisper backend. Falls back to the DeepSeek ASR proxy."""

    def __init__(
        self,
        model_name: str,
        device: str,
        compute_type: str,
        language: str,
        wake_model_name: str = "",
    ):
        self.model_name = model_name
        self.wake_model_name = (wake_model_name or "").strip()
        self.device = device
        self.compute_type = compute_type
        self.language = language
        self.model = None
        self.wake_model = None
        self.ready = False
        self.lock = threading.Lock()
        self.prewarm_event: threading.Event | None = None
        self._import_error: str | None = None
        self._checked = False
        self._warned = False
        self._wake_unavailable = False

    @staticmethod
    def _same_model_name(left: str, right: str) -> bool:
        if not left or not right:
            return False
        try:
            if os.path.exists(left) or os.path.exists(right):
                return os.path.normcase(os.path.abspath(left)) == os.path.normcase(
                    os.path.abspath(right)
                )
        except OSError:
            pass
        return left.strip().lower() == right.strip().lower()

    def _uses_separate_wake_model(self) -> bool:
        return bool(self.wake_model_name) and self.wake_model_name.strip().lower() not in (
            "same",
            "off",
            "none",
        ) and not self._same_model_name(self.wake_model_name, self.model_name)

    def _wake_label(self) -> str:
        name = self.wake_model_name.replace("\\", "/")
        if "faster-whisper-" in name:
            return name.split("faster-whisper-", 1)[1].split("/", 1)[0]
        base = os.path.basename(name.rstrip("/"))
        return base or name

    def available(self) -> bool:
        if not self._checked:
            self._checked = True
            try:
                import faster_whisper  # noqa: F401
            except Exception as exc:  # ImportError or a broken native dependency
                self._import_error = str(exc)
        if not self.available_cached():
            if not self._warned:
                self._warned = True
                print(
                    "Local ASR unavailable: install it with `pip install faster-whisper` "
                    f"({self._import_error})"
                )
            return False
        return True

    def available_cached(self) -> bool:
        return self._import_error is None

    def preload_async(self) -> None:
        if not self.available():
            return
        threading.Thread(target=self._preload, name="pc-agent-asr", daemon=True).start()

    def _preload(self) -> None:
        try:
            # Let the Miku TTS frontend finish its first CUDA warmup before
            # loading CTranslate2 models.  Loading the main and wake models
            # concurrently with that warmup can abort the process on Windows.
            if self.prewarm_event is not None:
                self.prewarm_event.wait(timeout=60.0)
            with self.lock:
                self._ensure_model()
                self._ensure_wake_model()
            self.ready = True
            extra = ""
            if self.wake_model is not None:
                extra = f"; wake verify: {self._wake_label()} ({self.device}, {self.compute_type})"
            print(
                f"Local ASR ready: {self.model_name} ({self.device}, {self.compute_type}){extra}"
            )
        except Exception as exc:
            print(f"Local ASR preload failed: {exc}")

    def _ensure_model(self):
        if self.model is not None:
            return self.model
        from faster_whisper import WhisperModel

        try:
            self.model = WhisperModel(
                self.model_name, device=self.device, compute_type=self.compute_type
            )
        except Exception:
            # A CUDA machine without the right cuDNN can fail at load time.
            # CPU int8 always exists and is fast enough for short commands.
            if self.device != "cpu" or self.compute_type != "int8":
                self.model = WhisperModel(self.model_name, device="cpu", compute_type="int8")
            else:
                raise
        return self.model

    def _ensure_wake_model(self):
        """Load the small English-only wake verifier, or fall back to main."""
        if not self._uses_separate_wake_model() or self._wake_unavailable:
            return None
        if self.wake_model is not None:
            return self.wake_model
        from faster_whisper import WhisperModel

        try:
            self.wake_model = WhisperModel(
                self.wake_model_name, device=self.device, compute_type=self.compute_type
            )
        except Exception as exc:
            # Never break wake verification because the helper model failed to
            # load (missing download, GPU memory pressure, bad path): use the
            # already loaded multilingual model from the caller instead.
            print(
                f"Wake ASR model unavailable ({self.wake_model_name}): {exc}; "
                "falling back to main ASR model",
                flush=True,
            )
            self._wake_unavailable = True
            return None
        return self.wake_model

    def transcribe(self, wav_bytes: bytes, wake_mode: bool = False) -> str:
        # Do not run CTranslate2 CUDA decoding concurrently with the Miku TTS
        # model's first warmup on Windows; simultaneous CUDA initialization can
        # abort the Python process. Once prewarm finishes this is a no-op.
        if self.prewarm_event is not None:
            self.prewarm_event.wait(timeout=60.0)
        # One device sends one utterance at a time. Serializing also protects
        # the model while the preload thread is still loading it.
        with self.lock:
            model = self._ensure_model()
            wake_model = self._ensure_wake_model() if wake_mode else None
            decode_model = wake_model if wake_model is not None else model
            self.ready = True
            # Opt-in local diagnostics: set ESP32_ASR_DEBUG_DIR to keep the
            # last few raw board clips for checking VAD/echo problems. Off by
            # default; nothing is saved unless the environment variable is set.
            debug_dir = os.environ.get("ESP32_ASR_DEBUG_DIR", "").strip()
            if debug_dir:
                try:
                    from datetime import datetime

                    directory = Path(debug_dir)
                    directory.mkdir(parents=True, exist_ok=True)
                    now = datetime.now()
                    stamp = now.strftime("%Y%m%d-%H%M%S-") + f"{now.microsecond // 1000:03d}"
                    (directory / f"asr-{stamp}.wav").write_bytes(wav_bytes)
                    for old in sorted(directory.glob("asr-*.wav"))[:-12]:
                        old.unlink(missing_ok=True)
                except Exception as exc:
                    print(f"ASR debug save failed: {exc}", flush=True)
            # Decode with the standard library instead of PyAV. Recent PyAV
            # releases removed the ``metadata_errors`` argument used by
            # faster-whisper's file loader; the board always sends 16 kHz
            # mono 16-bit PCM, so a numpy array is both simpler and reliable.
            import numpy as np

            with wave.open(io.BytesIO(wav_bytes), "rb") as wav:
                channels = wav.getnchannels()
                sample_width = wav.getsampwidth()
                sample_rate = wav.getframerate()
                frames = wav.readframes(wav.getnframes())
            if channels != 1 or sample_width != 2 or sample_rate != 16000:
                raise RuntimeError(
                    "expected 16 kHz mono 16-bit WAV, got "
                    f"{sample_rate} Hz, {channels} channel(s), {sample_width * 8}-bit"
                )
            audio = np.frombuffer(frames, dtype=np.int16).astype(np.float32) / 32768.0
            # The board's AFE AGC can hand us a very quiet utterance
            # (max RMS around 350). Whisper then treats the short command as
            # silence and emits its "please like and subscribe" hallucination.
            # Peak-normalize before decoding, with a bounded gain so a nearly
            # silent false wake is not amplified into noise.
            peak = float(np.max(np.abs(audio))) if audio.size else 0.0
            if peak > 1e-4:
                # The board's AFE can deliver normal speech at peak 0.02-0.04
                # and soft speech down to ~0.015 when the user is a little
                # farther away. The old 20x cap topped out around 0.5 and
                # Whisper then misdetected Chinese as Korean/Japanese or
                # returned an empty transcript. Boost up to 80x (near the
                # target peak) before the floor check; otherwise a real soft
                # command at 0.0178 is thrown away as "silence".
                gain = min(0.9 / peak, 80.0)
                audio = np.clip(audio * gain, -1.0, 1.0)
                print(
                    f"ASR normalize: peak={peak:.4f} gain={gain:.1f}",
                    flush=True,
                )
            # A nearly silent false wake should not reach Whisper at all. The
            # old 0.02 floor rejected real soft commands seen at 0.0178; the
            # KWS already passed and produced a speech-sized buffer, so only
            # true near-silence is skipped here. Anything noise-like that gets
            # through is rejected by the segment/hallucination filters below.
            if peak < 0.008:
                print(f"ASR skipped: peak={peak:.4f} below speech floor", flush=True)
                return ""
            # ``auto`` lets Whisper choose between Chinese and Japanese per
            # utterance. Forcing zh made Japanese speech come back as a Chinese
            # translation/transliteration, which the board then answered in the
            # wrong language.
            language = self.language.strip().lower()
            if language in ("", "auto", "detect"):
                language = None
            # Keep the decoder hint short. The old multi-sentence prompt leaked
            # back as complete hallucinated greetings ("おはようございます、
            # 初音ミクです…" / "大家好，我是初音未来…") whenever the board sent
            # a noisy or near-silent clip.
            prompt = None if wake_mode else "Hi Miku。"
            started = time.perf_counter()

            def decode(language_code, initial_prompt):
                extra = {"max_new_tokens": 24} if wake_mode else {}
                segments, info = decode_model.transcribe(
                    audio,
                    language=language_code,
                    vad_filter=False,
                    # Beam 1 is noticeably faster than 5 and is accurate enough
                    # for short commands. The wake word prompt biases the
                    # decoder toward the English name instead of a Chinese
                    # transliteration.
                    beam_size=1,
                    temperature=0.0,
                    condition_on_previous_text=False,
                    without_timestamps=True,
                    initial_prompt=initial_prompt,
                    **extra,
                )
                parts = []
                logprobs = []
                for segment in segments:
                    no_speech = float(getattr(segment, "no_speech_prob", 0.0) or 0.0)
                    logprob = float(getattr(segment, "avg_logprob", 0.0) or 0.0)
                    # Whisper emits low-confidence filler on noise. Dropping
                    # those segments here is what keeps a TTS tail or room
                    # noise from becoming a fake "command" that ends the
                    # follow-up session.
                    # Quiet board audio can produce a correct Chinese sentence
                    # with avg_logprob just below -1.0. Dropping it used to leave
                    # an empty transcript and then let a garbage Japanese retry
                    # win, so keep segments down to -1.35 and let the command
                    # filters/VAD decide. True noise still has no_speech > 0.8.
                    if no_speech > 0.8 or logprob < -1.35:
                        print(
                            f"ASR segment dropped: no_speech={no_speech:.2f} "
                            f"logprob={logprob:.2f} text={segment.text!r}",
                            flush=True,
                        )
                        continue
                    parts.append(segment.text)
                    logprobs.append(logprob)
                text = "".join(parts).strip()
                avg_logprob = sum(logprobs) / len(logprobs) if logprobs else -2.0
                return text, info, avg_logprob

            detected = language
            if wake_mode:
                # The wake phrase is English ("Hi Miku"). Forcing English
                # avoids the Japanese phonetic output ("Hi Amigo" / "はい、
                # Miku") that language detection sometimes picks for a short
                # accented phrase, and is required by the English-only fast
                # wake verifier model.
                text, info, score = decode("en", None)
            else:
                text, info, score = decode(language, prompt)
            if language is None and not wake_mode:
                detected = getattr(info, "language", None)
                probability = getattr(info, "language_probability", None)
                if detected:
                    print(
                        f"ASR language: {detected}"
                        + (f" ({probability:.2f})" if probability is not None else ""),
                        flush=True,
                    )
                # Short Japanese utterances are often auto-detected as English
                # or Chinese. Whisper then translates/transcribes them instead
                # of writing Japanese ("I'm going to call you" instead of
                # "電話するね", or "現在幾點?" instead of "今、何時？"). The
                # board would then answer in the wrong language. Retry as
                # Japanese whenever the automatic decision is uncertain, and
                # prefer a decode that contains kana. A Mandarin utterance
                # decoded as Japanese almost always has a clearly worse score,
                # so keep the original unless the Japanese decode is credible.
                detected_language = detected.lower() if detected else ""
                # A quiet Chinese command can be decoded as Traditional
                # Chinese with a low logprob. If the Chinese text already has
                # unmistakable Mandarin function words, do not let a noisy
                # Japanese retry overwrite it. Japanese kanji-only time
                # questions (for example "現在幾點?") do not contain these
                # words, so they can still take the Japanese retry path.
                zh_prefer_hints = (
                    "甚麼", "什么", "是甚麼", "是什么", "時間", "时间",
                    "今天", "幾號", "几号", "嗎", "吗", "呢", "請問", "请问",
                    "幫我", "帮我", "是", "的",
                )
                prefer_zh = detected_language == "zh" and any(
                    hint in text for hint in zh_prefer_hints
                )
                retry_ja = not prefer_zh and (
                    (
                        detected_language == "en"
                        and (probability is None or probability < 0.55)
                    )
                    or (
                        detected_language == "zh"
                        and (probability is None or probability < 0.78)
                    )
                )
                if retry_ja:
                    ja_text, _, ja_score = decode("ja", prompt)
                    hiragana = sum(1 for ch in ja_text if "\u3040" <= ch <= "\u309f")
                    kana = sum(1 for ch in ja_text if "\u3040" <= ch <= "\u30ff")
                    print(
                        f"ASR low-confidence {detected_language} retry: "
                        f"{detected_language}_text={text!r} ja={ja_text!r} "
                        f"hiragana={hiragana} kana={kana} "
                        f"score={ja_score:.2f} ({detected_language}={score:.2f})",
                        flush=True,
                    )
                    # A short Japanese phrase can be written with kanji only
                    # (for example "今何時?"), so requiring kana rejects a
                    # correct Japanese retry and leaves the Chinese decode
                    # "現在幾點?" in place. When the automatic Chinese decision
                    # is already uncertain, accept the Japanese decode if it is
                    # clearly more confident; Mandarin decoded as Japanese is
                    # normally scored worse, so this does not flip ordinary
                    # Chinese commands.
                    if detected_language == "zh":
                        # A kanji-only Japanese decode must be both clearly
                        # better than Chinese and credible on its own. The old
                        # relative-only rule accepted a garbage "-0.48" decode
                        # when the Chinese side was "-2.00", turning a quiet
                        # Chinese question into a Japanese reply.
                        accept_ja = (
                            (
                                hiragana >= 1
                                and ja_score >= score - 0.25
                                and ja_score >= -0.85
                            )
                            or (
                                kana >= 2
                                and ja_score >= score - 0.10
                                and ja_score >= -0.80
                            )
                            or (
                                kana == 0
                                and ja_score >= score + 0.25
                                and ja_score >= -0.45
                            )
                        )
                    else:
                        accept_ja = (
                            (hiragana >= 1 and ja_score >= -0.85)
                            or (
                                kana >= 2
                                and ja_score >= score + 0.1
                                and ja_score >= -0.80
                            )
                            or (
                                ja_score >= score + 0.10
                                and ja_score >= -0.45
                            )
                        )
                    if accept_ja:
                        text = ja_text
                        detected = "ja"
                        score = ja_score
                # Short Japanese "何時" is occasionally decoded as the
                # homophone-ish "いつ" (for example "今何時？" -> "今いつ。").
                # In a voice assistant that changes a time question into a
                # different question and sends it to the cloud. Restore the
                # domain word only in the "今いつ" pattern; standalone "いつ"
                # remains untouched.
                if detected and detected.lower() == "ja":
                    fixed = text.replace("今いつ", "今何時").replace("いまいつ", "今何時")
                    if fixed != text:
                        print(f"ASR Japanese time normalization: {text!r} -> {fixed!r}", flush=True)
                        text = fixed
                # A short/quiet Chinese or Japanese clip is sometimes
                # mislabelled by language detection as Korean/Nynorsk (for
                # example ko at 0.48). The initial wrong-language decode then
                # produces no segments at all, even though the command is in
                # the clip. Retry in zh first, then ja when Chinese is not a
                # credible fit. Keep the Japanese-biased comparison for the
                # ambiguous case so a Chinese command is not replaced by a
                # lower-confidence Japanese translation, while real Japanese
                # audio can still win when its forced decode is clearly better.
                if not detected_language or detected_language not in ("zh", "ja", "en"):
                    print(
                        f"ASR language {detected or 'unknown'} outside zh/ja/en; retrying zh/ja",
                        flush=True,
                    )
                    zh_text, _, zh_score = decode("zh", prompt)
                    zh_has_han = any("\u4e00" <= ch <= "\u9fff" for ch in zh_text)
                    zh_has_kana = any("\u3040" <= ch <= "\u30ff" for ch in zh_text)
                    zh_ok = (
                        bool(zh_text)
                        and zh_has_han
                        and not zh_has_kana
                        and zh_score >= -1.05
                    )
                    print(
                        f"ASR outside-set retry zh: {zh_text!r} "
                        f"score={zh_score:.2f} usable={zh_ok}",
                        flush=True,
                    )
                    chosen = False
                    if zh_ok and zh_score >= -0.75:
                        text = zh_text
                        detected = "zh"
                        score = zh_score
                        chosen = True
                    else:
                        ja_text, _, ja_score = decode("ja", prompt)
                        kana = sum(1 for ch in ja_text if "\u3040" <= ch <= "\u30ff")
                        ja_ok = (
                            bool(ja_text)
                            and ja_score >= -1.05
                            and (kana >= 1 or ja_score >= -0.5)
                        )
                        print(
                            f"ASR outside-set retry ja: {ja_text!r} kana={kana} "
                            f"score={ja_score:.2f} usable={ja_ok}",
                            flush=True,
                        )
                        if ja_ok and (not zh_ok or ja_score >= zh_score + 0.15):
                            text = ja_text
                            detected = "ja"
                            score = ja_score
                            chosen = True
                        elif zh_ok:
                            text = zh_text
                            detected = "zh"
                            score = zh_score
                            chosen = True
                    if not chosen:
                        print(
                            f"ASR language {detected} outside zh/ja/en; treating as no speech",
                            flush=True,
                        )
                        text = ""
            # Whisper without the wake prompt sometimes hears the user's
            # "Hi Miku" as "Hi Amigo", "Hi Meekle", "Hi Miko", "Hi Miguel",
            # etc. Normalize all close phonetic forms of the second word; the
            # local KWS already proved there is a wake-sized acoustic event.
            # No prompt is used, so silence/noise cannot echo a fake wake.
            if wake_mode and text:
                before = text
                text = _normalize_wake_near_misses(text)
                if text != before:
                    print(
                        f"ASR wake near-miss normalized: {before!r} -> {text!r}",
                        flush=True,
                    )

            # Whisper is known to invent video-outro phrases when the input is
            # mostly silence, noise, or music. The board already VAD-gates, but
            # a mis-triggered wake can still produce a few seconds of room
            # noise. Treat these as "no command" instead of sending them to the
            # chat model.
            # The initial_prompt text leaks back on silence / TTS tails. Remove
            # just the prompt phrase: the transcript may also contain a real
            # command after it (e.g. "唤醒词是 Hi Miku。今天几号？"), which must
            # not be thrown away with the hallucination.
            prompt_echoes = (
                "唤醒词是 Hi Miku", "唤醒词是Hi Miku", "唤醒词是 hi miku",
                "Wake word is Hi Miku",
                "你好，我是初音未来", "你好,我是初音未来",
                "こんにちは、初音ミクです", "こんにちは、初音ミク",
                "こんにちは初音ミクです", "こんにちは初音ミク",
            )
            prompt_echo_found = False
            for echo in prompt_echoes:
                if echo in text:
                    text = text.replace(echo, "")
                    prompt_echo_found = True
            if prompt_echo_found:
                text = text.strip("，。！？!?、；;：: \t\r\n")
                if text:
                    print(f"ASR prompt echo stripped, kept: {text!r}", flush=True)
                else:
                    print("ASR prompt echo filtered", flush=True)
            hallucination_markers = (
                "请不吝点赞", "明镜与点点", "YoYo Television", "字幕由",
                "Amara.org", "感谢观看", "Thanks for watching", "订阅我的频道",
                # Whisper invents music-credit lines when it hears the board's
                # own TTS tail or background music. The board drains playback
                # before re-listening, but keep this as a safety net.
                "词曲 李宗盛", "词曲李宗盛", "作词 李宗盛", "作词李宗盛",
                "作曲 李宗盛", "作曲李宗盛", "演唱 李宗盛", "演唱李宗盛",
                "李宗盛 词曲", "李宗盛词曲", "李宗盛 作词", "李宗盛 作曲",
                "词曲：李宗盛", "作词：李宗盛", "作曲：李宗盛",
                # Whisper's Japanese outro hallucination on noise / music.
                "ご視聴ありがとうございました", "ご視聴ありがとうございます",
                "チャンネル登録お願いします", "チャンネル登録よろしくお願いします",
            )
            if (text and any(marker in text for marker in hallucination_markers)) or text.strip(
                "，。！？!?、；;：: \t\r\n"
            ) == "李宗盛":
                print(f"ASR hallucination filtered: {text!r}", flush=True)
                text = ""
            elif re.search(
                r"(词曲|作词|作曲|演唱)\s*[：: ]?\s*李宗盛|李宗盛\s*(词曲|作词|作曲|演唱)",
                text,
            ):
                print(f"ASR music-credit hallucination filtered: {text!r}", flush=True)
                text = ""
            elif text and len(text) > 30 and any(
                marker in text
                for marker in ("初音未来", "初音ミク", "おはようございます", "大家好，我是")
            ):
                # The old multi-sentence wake prompt leaked back as a long
                # greeting whenever the clip was noise. A real command that
                # mentions Miku is short ("初音未来是谁"), so only drop the
                # long, prompt-like paragraphs.
                print(f"ASR prompt hallucination filtered: {text!r}", flush=True)
                text = ""
            elif (
                detected
                and str(detected).lower() == "ja"
                and score < -0.55
                and text.strip("。．.!！?？、, \t\r\n")
                in {
                    "こんにちは", "こんにちはー", "こんばんは", "おはよう",
                    "おはようございます", "ありがとうございました",
                    "ご視聴ありがとうございました", "おやすみなさい",
                }
            ):
                # A quiet/noisy clip with low-confidence Chinese detection
                # made the Japanese retry invent a bare greeting
                # ("こんにちは。", score -0.66). A real greeting is much more
                # confident; do not turn background noise or a beep tail into
                # a spoken Japanese reply.
                print(
                    f"ASR low-confidence Japanese greeting filtered: "
                    f"{text!r} (score={score:.2f})",
                    flush=True,
                )
                text = ""
            elif re.fullmatch(r"\s*(Hi\s+)?Miku[。.!?！？]*\s*", text, re.IGNORECASE):
                # Keep a non-empty wake-only transcript. The board uses it to
                # distinguish a real "Hi Miku" wake (answer "我在") from an
                # empty silence/noise clip after a false KWS hit (stay asleep).
                print(f"ASR wake-only normalized: {text!r}", flush=True)
                text = "Hi Miku"
            # Whisper often writes the English wake word as "咪咕" in Chinese
            # speech. Normalize the common variants so the board can strip it.
            for variant in ("咪咕", "咪古", "米谷", "米古", "米库", "咪库", "米酷"):
                if text.startswith(variant):
                    text = "Hi Miku" + text[len(variant):]
                    break
            if detected and str(detected).lower() == "zh":
                simplified = to_simplified_chinese(text)
                if simplified != text:
                    print(
                        f"ASR Chinese script normalization: {text!r} -> {simplified!r}",
                        flush=True,
                    )
                    text = simplified
            elapsed_ms = (time.perf_counter() - started) * 1000.0
            print(f"ASR local: {elapsed_ms:.0f} ms, wake_mode={wake_mode}, text={text!r}", flush=True)
            return text

    def describe(self) -> str:
        if not self.available():
            return "deepseek (local unavailable)"
        description = f"local {self.model_name}" + ("" if self.ready else " (warming up)")
        if self._uses_separate_wake_model():
            if self.wake_model is not None:
                description += f" [wake verify: {self._wake_label()}]"
            elif self._wake_unavailable:
                description += " [wake verify: main fallback]"
            else:
                description += f" [wake verify: {self._wake_label()} warming up]"
        return description


def _zh_digit(digit: int) -> str:
    return "零一二三四五六七八九"[digit]


def _zh_number(value: int) -> str:
    """Small integer to spoken Chinese (dates, times, percentages)."""
    if value < 0:
        return "负" + _zh_number(-value)
    if value < 10:
        return _zh_digit(value)
    if value < 20:
        return "十" + (_zh_digit(value % 10) if value % 10 else "")
    if value < 100:
        return _zh_digit(value // 10) + "十" + (_zh_digit(value % 10) if value % 10 else "")
    if value < 1000:
        hundreds, rest = divmod(value, 100)
        out = _zh_digit(hundreds) + "百"
        if rest == 0:
            return out
        if rest < 10:
            return out + "零" + _zh_digit(rest)
        return out + _zh_number(rest)
    return "".join(_zh_digit(int(ch)) for ch in str(value))


def detect_tts_language(text: str) -> str:
    """Return the language tag for a reply.

    Japanese text contains kana; Chinese text contains Han characters; a reply
    with only Latin letters is English. GSV-TTS-Lite only has Chinese/Japanese
    frontends, so English must go to the SAPI fallback. Passing English through
    the Chinese frontend produced 30+ s of garbled audio and made the board
    look frozen.
    """
    has_kana = False
    has_han = False
    has_latin = False
    for ch in text:
        if "\u3040" <= ch <= "\u30ff":
            has_kana = True
        elif "\u4e00" <= ch <= "\u9fff":
            has_han = True
        elif ch.isascii() and ch.isalpha():
            has_latin = True
    if has_kana:
        return "ja"
    if has_han:
        return "zh"
    if has_latin:
        return "en"
    return "zh"


def normalize_miku_text(text: str, language: str = "zh") -> str:
    """Make text safe for the GSV-TTS-Lite frontend.

    The frontend intermittently returns "Text processing produced no valid
    segments" for short date phrases such as ``今天是2026年12月3号。`` while
    the same date written as ``2026年12月3日`` works. Spell dates/times out in
    Chinese and drop characters the frontend cannot pronounce. This keeps the
    reply on the Miku voice instead of falling back to Windows SAPI.
    """
    text = text.strip()
    if not text:
        return "はい" if language == "ja" else "好的"

    if language == "zh":
        # Dates and times: 2026年12月3号 -> 二零二六年十二月三日
        text = re.sub(
            r"(\d{4})\s*年",
            lambda m: "".join(_zh_digit(int(ch)) for ch in m.group(1)) + "年",
            text,
        )
        text = re.sub(r"(\d{1,2})\s*月", lambda m: _zh_number(int(m.group(1))) + "月", text)
        text = re.sub(r"(\d{1,2})\s*[号日]", lambda m: _zh_number(int(m.group(1))) + "日", text)
        text = re.sub(r"(\d{1,2})\s*点", lambda m: _zh_number(int(m.group(1))) + "点", text)
        text = re.sub(r"(\d{1,2})\s*分", lambda m: _zh_number(int(m.group(1))) + "分", text)
        # The LLM sometimes writes the day as ``五号`` instead of ``五日``. The
        # GSV-TTS-Lite frontend rejects those Chinese-numeral date fragments with
        # "Text processing produced no valid segments", which is what caused the
        # date reply to fall back to Windows SAPI.
        text = re.sub(r"([零〇一二三四五六七八九十两]+)\s*号", r"\1日", text)
        # Fix common heteronyms on a private copy for TTS only; the board/logs
        # keep the original text. See miku_pronunciation.py.
        from miku_pronunciation import apply_zh_tts_overrides

        text = apply_zh_tts_overrides(text)

    # GSV-TTS-Lite turns "…" into a standalone pause phone. Consecutive
    # ellipses (common in LLM replies, e.g. "嗯……") collapse to one pause token,
    # and this Miku fine-tune often garbles or drags audio after it. Replace
    # every ellipsis form with ordinary clause punctuation before synthesis;
    # the trailing-punctuation rule below turns a sentence-final one into "。".
    ellipsis = r"\s*(?:…|\.{3,}|。{3,})+\s*"
    if language == "ja":
        text = re.sub(ellipsis, "、", text)
    elif language == "en":
        text = re.sub(ellipsis, ", ", text)
    else:
        text = re.sub(ellipsis, "，", text)

    # Markdown/emoji/control characters are not part of the voice model.
    text = re.sub(r"[\U0001F000-\U0001FAFF\u2600-\u27BF]", "", text)
    text = re.sub(r"[`*_#>|~\[\]{}]", "", text)
    text = re.sub(r"\s+", " ", text).strip()

    # The board splits replies on commas, so a sentence fragment can arrive
    # ending in ``，``. The frontend needs a terminal punctuation mark.
    terminal = "." if language == "en" else "。"
    text = re.sub(r"[，,、；;：:]+$", terminal, text)
    if text and text[-1] not in "。！？!?….":
        text += terminal

    return text or ("はい" if language == "ja" else "好的")


def simplify_miku_text(text: str, language: str = "zh") -> str:
    """Last-resort retry text: keep only characters the voice can pronounce."""
    if language == "ja":
        # Keep hiragana/katakana; stripping them was the second reason the
        # Japanese retry still failed.
        text = re.sub(
            r"[^\u3040-\u30ff\u4e00-\u9fffA-Za-z0-9，。！？、,.!?;；:： ]", "", text
        )
    else:
        text = re.sub(r"[^\u4e00-\u9fffA-Za-z0-9，。！？、,.!?;；:： ]", "", text)
    text = re.sub(r"\s+", " ", text).strip()
    return text


def add_clause_break(text: str) -> str:
    """Insert a short pause after a leading adverb/conjunction.

    The GSV-TTS-Lite frontend occasionally rejects a short sentence that starts
    with a bare conjunction ("或者直接打开音乐播放。"). A comma after the first
    phrase makes the frontend accept it without adding an audible filler word.
    """
    for prefix in (
        "正好", "刚好", "恰好", "其实", "当然", "不过", "然后", "所以",
        "因为", "如果", "或者", "还是", "另外", "还有",
    ):
        if text.startswith(prefix) and len(text) > len(prefix) + 1:
            rest = text[len(prefix):]
            if not rest.startswith(("，", ",", "。")):
                return prefix + "，" + rest
    return text


class MikuTTS:
    """Local GPT-SoVITS (GSV-TTS-Lite) voice using a Miku reference clip.

    The reference clip is kept outside the repository. It is used only for
    zero-shot timbre/style transfer; the model itself is open-source.
    """

    def __init__(
        self,
        ref_audio: str,
        prompt_text: str,
        models_dir: str,
        device: str = "cuda",
        enabled: bool = True,
        gpt_model: str | None = None,
        sovits_model: str | None = None,
    ):
        self.ref_audio = ref_audio
        self.prompt_text = prompt_text.strip()
        self.models_dir = models_dir
        self.device = device
        self.enabled = enabled
        self.gpt_model = gpt_model if gpt_model and os.path.isfile(gpt_model) else None
        self.sovits_model = (
            sovits_model if sovits_model and os.path.isfile(sovits_model) else None
        )
        self.engine = None
        self.ready = False
        self.lock = threading.Lock()
        self._checked = False
        self._import_error: str | None = None
        self._load_error: str | None = None
        self.last_voice: str | None = None
        self._last_use = 0.0
        self._keepalive_stop = threading.Event()
        self.prewarm_done = threading.Event()

    def available(self) -> bool:
        if not self.enabled:
            return False
        if not self.ref_audio or not os.path.isfile(self.ref_audio):
            self._import_error = f"reference audio not found: {self.ref_audio}"
            return False
        if not self._checked:
            self._checked = True
            try:
                import gsv_tts  # noqa: F401
            except Exception as exc:
                self._import_error = str(exc)
        return self._import_error is None

    def preload_async(self) -> None:
        if not self.available():
            self.prewarm_done.set()
            if self._import_error:
                print(f"Miku TTS unavailable: {self._import_error}")
            return
        threading.Thread(target=self._preload, name="pc-agent-miku", daemon=True).start()

    def _preload(self) -> None:
        try:
            with self.lock:
                engine = self._ensure_engine()
                # Warm up every supported frontend so the first real reply in
                # any language stays on the Miku voice and does not pay the
                # lazy G2P/BERT load cost (English used to take ~8 s on the
                # first request and fall back to Windows SAPI).
                self._infer_locked(
                    engine, "你好，我是初音未来。", check_duration=False, language="zh"
                )
                self._infer_locked(
                    engine, "こんにちは、初音ミクです。", check_duration=False, language="ja"
                )
                self._infer_locked(
                    engine, "Hello, I am Hatsune Miku.", check_duration=False, language="en"
                )
            self.ready = True
            print(f"Miku TTS ready: {self.ref_audio} (device={self.device})")
            threading.Thread(
                target=self._keepalive,
                name="pc-agent-miku-keepalive",
                daemon=True,
            ).start()
        except Exception as exc:
            self._load_error = str(exc)
            print(f"Miku TTS preload failed: {exc}")
        finally:
            self.prewarm_done.set()

    def _keepalive(self) -> None:
        """Keep the CUDA context and GPT-SoVITS weights warm.

        The first inference after a long idle period was taking 6+ seconds and
        could leave the CUDA context in an error state, after which every TTS
        request fell back to SAPI. A tiny periodic inference avoids both.
        """
        while not self._keepalive_stop.wait(180.0):
            if not self.ready or self.engine is None:
                continue
            if (time.time() - self._last_use) < 120.0:
                continue
            if not self.lock.acquire(blocking=False):
                continue
            try:
                self._infer_locked(self.engine, "你好，今天天气不错。", check_duration=False)
                self._last_use = time.time()
            except Exception as exc:
                print(f"Miku TTS keepalive failed: {exc}")
            finally:
                self.lock.release()

    @staticmethod
    def _patch_v2_loader() -> None:
        """The public Miku fine-tune is a GPT-SoVITS v2 checkpoint.

        GSV-TTS-Lite can load v2 weights but does not label the checkpoint
        version in this file. Treat an unlabelled SoVITS checkpoint as v2.
        """
        import gsv_tts.Loader as loader

        if getattr(loader, "_pc_agent_v2_patch", False):
            return
        original_load_sovits = loader.load_sovits

        def load_sovits(path):
            data, version = original_load_sovits(path)
            if version is None:
                version = "v2"
            return data, version

        loader.load_sovits = load_sovits
        loader._pc_agent_v2_patch = True

    def _ensure_engine(self):
        if self.engine is not None:
            return self.engine
        # Register common Chinese polyphone corrections before GSV builds its
        # pypinyin G2P, so warm-up and the first real reply both use them.
        from miku_pronunciation import install_zh_pronunciation_overrides

        install_zh_pronunciation_overrides()
        from gsv_tts import TTS

        if self.gpt_model and self.sovits_model:
            self._patch_v2_loader()
        self.engine = TTS(models_dir=self.models_dir, device=self.device)
        return self.engine

    def _infer_locked(
        self, engine, text: str, check_duration: bool = True, language: str = "zh"
    ):
        attempts = [True, False] if self.gpt_model and self.sovits_model else [False]
        last_error = None
        clip = None
        for use_finetune in attempts:
            try:
                kwargs = {}
                if use_finetune:
                    kwargs = {
                        "gpt_model": self.gpt_model,
                        "sovits_model": self.sovits_model,
                    }
                clip = engine.infer(
                    self.ref_audio,
                    self.ref_audio,
                    self.prompt_text,
                    text,
                    text_language=language,
                    prompt_language="zh",
                    top_k=15,
                    top_p=0.9,
                    temperature=0.5,
                    repetition_penalty=1.35,
                    noise_scale=0.5,
                    speed=1.0,
                    **kwargs,
                )
                break
            except Exception as exc:
                last_error = exc
                if use_finetune:
                    print(f"Miku fine-tune failed, trying base model: {exc}")
        if clip is None:
            raise last_error or RuntimeError("Miku inference failed")

        audio = clip.audio_data
        sample_rate = int(clip.samplerate)
        spoken_chars = sum(
            1
            for ch in text
            if not ch.isspace() and ch not in "，。！？、,.!?;；:："
        )
        duration = len(audio) / sample_rate if sample_rate else 0.0
        if check_duration and duration < max(0.30, 0.05 * max(1, spoken_chars)):
            raise ValueError(
                f"Miku output is implausibly short ({duration:.2f}s for {spoken_chars} chars)"
            )
        if check_duration and duration > MIKU_MAX_AUDIO_SECONDS:
            raise ValueError(
                f"Miku output is implausibly long ({duration:.2f}s for {spoken_chars} chars)"
            )
        if check_duration and language == "en":
            # English is a cross-lingual path on this fine-tune and can
            # occasionally sample a long rambling take (e.g. 16 s for one
            # short sentence). Reject it and let synthesize() resample rather
            # than playing minutes of gibberish to the board.
            max_english_seconds = max(1.6, 1.2 + 0.14 * spoken_chars)
            if duration > max_english_seconds:
                raise ValueError(
                    f"Miku English output is implausibly long "
                    f"({duration:.2f}s for {spoken_chars} chars)"
                )
        return audio, sample_rate

    def synthesize(self, text: str) -> bytes:
        language = detect_tts_language(text)
        text = normalize_miku_text(text, language=language)
        if not text:
            raise ValueError("empty TTS text")
        with self.lock:
            engine = self._ensure_engine()
            try:
                audio, sample_rate = self._infer_locked(
                    engine, text, language=language
                )
            except Exception as first_error:
                # A transient frontend failure on a date/phrase should not
                # immediately downgrade the reply to SAPI. Try once with a
                # stricter character set.
                retry = simplify_miku_text(text, language=language)
                if not retry:
                    raise
                if retry == text:
                    # Retry even when the character set did not change: the
                    # frontend failure can be transient. If it keeps rejecting
                    # a short clause, a comma after the leading phrase gives
                    # the frontend a segment without adding a spoken "嗯".
                    retry = add_clause_break(text) if language == "zh" else text
                print(f"Miku retry with adjusted text after: {first_error}")
                audio, sample_rate = self._infer_locked(
                    engine, retry, language=language
                )
            self.ready = True
            self._last_use = time.time()
        return _audio_to_16k_wav(audio, sample_rate)

    def describe(self) -> str:
        if not self.available():
            return "windows-sapi (Miku unavailable)"
        if self._load_error:
            return f"windows-sapi (Miku load failed: {self._load_error[:120]})"
        variant = "fine-tune" if self.gpt_model and self.sovits_model else "base"
        return f"miku (GSV-TTS-Lite {variant})" + (
            "" if self.ready else " (warming up)"
        )


def _audio_to_16k_wav(audio, sample_rate: int) -> bytes:
    """Convert model float audio to the board's 16 kHz mono 16-bit WAV."""
    import numpy as np

    audio = np.asarray(audio, dtype=np.float32).reshape(-1)
    if sample_rate != 16000:
        try:
            from math import gcd

            from scipy.signal import resample_poly

            divisor = gcd(sample_rate, 16000)
            audio = resample_poly(audio, 16000 // divisor, sample_rate // divisor)
        except Exception:
            # Linear interpolation is only a last-resort fallback.
            audio = np.interp(
                np.linspace(0, len(audio), int(len(audio) * 16000 / sample_rate), endpoint=False),
                np.arange(len(audio)),
                audio,
            )
    pcm = np.clip(audio, -1.0, 1.0)
    pcm = (pcm * 32767.0).astype("<i2")
    buffer = io.BytesIO()
    with wave.open(buffer, "wb") as wav:
        wav.setnchannels(1)
        wav.setsampwidth(2)
        wav.setframerate(16000)
        wav.writeframes(pcm.tobytes())
    return buffer.getvalue()


def synthesize_tts(
    text: str, voice: str, miku: MikuTTS | None, use_miku: bool
) -> tuple[bytes, str]:
    """Use Miku when its model is warm; otherwise use SAPI as a safe fallback."""
    tts_language = detect_tts_language(text)
    # The Miku fine-tune is a Chinese model with Chinese, Japanese and
    # English frontends. Keep all three on the Miku voice instead of swapping
    # English to a Windows SAPI voice.
    if (
        use_miku
        and miku is not None
        and miku.available()
        and miku.ready
        and len(text) <= MIKU_MAX_CHARS
    ):
        try:
            wav = miku.synthesize(text)
            miku.last_voice = MIKU_VOICE_NAME
            return wav, MIKU_VOICE_NAME
        except Exception as exc:
            print(f"Miku TTS failed; falling back to SAPI: {exc}")
            if miku is not None:
                miku.last_voice = f"SAPI fallback ({exc})"
    # If the Miku model rejects a Japanese reply, the Chinese SAPI voice
    # cannot pronounce it. Use the installed Japanese voice instead. English
    # gets the installed English voice rather than the Chinese one.
    if tts_language == "ja":
        fallback_voice = DEFAULT_JA_TTS_VOICE
    elif tts_language == "en":
        fallback_voice = DEFAULT_EN_TTS_VOICE
    else:
        fallback_voice = voice or DEFAULT_TTS_VOICE
    if miku is not None:
        miku.last_voice = f"SAPI ({fallback_voice})"
    return synthesize_wav(text, fallback_voice), fallback_voice


class AgentConfig:
    def __init__(
        self,
        args: argparse.Namespace,
        api_key: str,
        local_asr: LocalASR,
        miku_tts: MikuTTS | None,
    ):
        self.base_url = args.base_url.rstrip("/") or DEFAULT_DEEPSEEK_BASE
        self.api_key = api_key
        self.asr_mode = args.asr
        self.local_asr = local_asr
        self.miku = miku_tts
        self.tts_mode = args.tts
        self.upstream_timeout = args.upstream_timeout
        self.http_port = args.http_port
        self.model = args.model.strip() or DEFAULT_MODEL
        self.system_prompt = args.system_prompt.strip()
        self.tts_voice = args.tts_voice.strip()
        self.relay_token = (args.relay_token or "").strip()
        self.allowed_clients = {
            client.strip() for client in (args.allow_client or []) if client.strip()
        }


class AgentHTTPServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    sampler: "Sampler"
    config: AgentConfig

    def handle_error(self, request, client_address):
        # The ESP32 and PowerShell both close keep-alive sockets abruptly; that
        # must not print a traceback every second.
        exc = sys.exc_info()[1]
        if isinstance(exc, (ConnectionResetError, BrokenPipeError, ConnectionAbortedError)):
            return
        super().handle_error(request, client_address)


class AgentRequestHandler(BaseHTTPRequestHandler):
    server_version = "ESP32P4PCAgent/1.0"
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt: str, *args) -> None:
        # Keep the console readable; the sampler already prints a status line.
        pass

    @property
    def config(self) -> AgentConfig:
        return self.server.config  # type: ignore[attr-defined]

    @property
    def sampler(self) -> "Sampler":
        return self.server.sampler  # type: ignore[attr-defined]

    def _client_allowed(self) -> bool:
        allowed = self.config.allowed_clients
        return not allowed or (self.client_address[0] in allowed)

    def _authorized(self) -> bool:
        token = self.config.relay_token
        if not token:
            return True
        auth = (self.headers.get("Authorization") or "").strip()
        if auth == f"Bearer {token}":
            return True
        return (self.headers.get("X-Relay-Token") or "").strip() == token

    def _reject_unauthorized(self) -> None:
        self._send_json(401, {"error": {"message": "unauthorized"}})

    def _send_bytes(
        self, status: int, body: bytes, content_type: str, extra_headers: dict[str, str] | None = None
    ) -> None:
        self.send_response(status)
        self.send_header("Content-Type", content_type or "application/octet-stream")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Access-Control-Allow-Origin", "*")
        for key, value in (extra_headers or {}).items():
            self.send_header(key, value)
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def _send_json(self, status: int, payload: dict, extra_headers: dict[str, str] | None = None) -> None:
        body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        self._send_bytes(status, body, "application/json; charset=utf-8", extra_headers)

    def _read_body(self) -> bytes | None:
        try:
            length = int(self.headers.get("Content-Length") or 0)
        except ValueError:
            self._send_json(400, {"error": {"message": "invalid Content-Length"}})
            return None
        if length <= 0:
            self._send_json(400, {"error": {"message": "empty request body"}})
            return None
        if length > MAX_REQUEST_BYTES:
            self._send_json(413, {"error": {"message": "request body too large"}})
            return None
        body = self.rfile.read(length)
        if len(body) != length:
            self._send_json(400, {"error": {"message": "truncated request body"}})
            return None
        return body

    def _tts_state(self) -> tuple[str, str]:
        miku = self.config.miku
        use_miku = self.config.tts_mode in ("auto", "miku") and miku is not None and miku.available()
        if use_miku and miku is not None:
            backend = miku.describe()
            if miku.last_voice and miku.last_voice != MIKU_VOICE_NAME:
                backend = f"{backend} [last: {miku.last_voice}]"
            return backend, miku.last_voice or MIKU_VOICE_NAME
        return "windows-sapi", self.config.tts_voice or DEFAULT_TTS_VOICE

    def _status_payload(self) -> dict:
        snapshot, sampled_at, age = self.sampler.status()
        tts_backend, tts_voice = self._tts_state()
        return {
            "ok": True,
            "monitor_ready": snapshot is not None,
            "monitor_age_s": round(age, 2) if sampled_at else None,
            "deepseek_key": bool(self.config.api_key),
            "asr": self.config.local_asr.describe() if self.config.asr_mode != "deepseek"
            else "deepseek",
            "model": self.config.model,
            "system_prompt": bool(self.config.system_prompt),
            "tts": tts_backend,
            "tts_voice": tts_voice,
            "http_port": self.config.http_port,
            "base_url": self.config.base_url,
            "relay_auth": bool(self.config.relay_token),
            "allowed_clients": sorted(self.config.allowed_clients),
        }

    def _config_payload(self) -> dict:
        tts_backend, tts_voice = self._tts_state()
        return {
            "provider": "deepseek",
            "model": self.config.model,
            "asr": self.config.local_asr.describe() if self.config.asr_mode != "deepseek"
            else "deepseek",
            "voice": tts_voice,
            "tts": tts_backend,
            "chat_path": "/v1/chat/completions",
            "asr_path": "/v1/tools/asr",
            "tts_path": "/v1/tts",
        }

    def _apply_chat_overrides(self, body: bytes) -> bytes:
        """Let the PC, not the board, choose the model/system prompt."""
        if not (self.config.model or self.config.system_prompt):
            return body
        try:
            payload = json.loads(body)
        except Exception:
            return body
        if not isinstance(payload, dict):
            return body
        if self.config.model:
            payload["model"] = self.config.model
        if self.config.system_prompt:
            messages = payload.get("messages")
            if isinstance(messages, list):
                replaced = False
                for message in messages:
                    if isinstance(message, dict) and message.get("role") == "system":
                        base = message.get("content")
                        if not isinstance(base, str):
                            base = ""
                        message["content"] = (
                            base + "\n\n" + self.config.system_prompt
                            if base else self.config.system_prompt
                        )
                        replaced = True
                        break
                if not replaced:
                    messages.insert(0, {"role": "system", "content": self.config.system_prompt})
        return json.dumps(payload, ensure_ascii=False).encode("utf-8")

    def do_OPTIONS(self) -> None:
        self.send_response(204)
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Authorization, Content-Type")
        self.send_header("Content-Length", "0")
        self.end_headers()

    def do_GET(self) -> None:
        path = urllib.parse.urlparse(self.path).path
        if path in ("/", "/index.html"):
            self._send_status_page()
            return
        if path in ("/health", "/status"):
            self._send_json(200, self._status_payload())
            return
        if path in ("/v1/config", "/config"):
            self._send_json(200, self._config_payload())
            return
        if path in ("/monitor", "/v1/monitor"):
            snapshot, _sampled_at, _age = self.sampler.status()
            if snapshot is None:
                self._send_json(503, {"error": {"message": "monitor sampler warming up"}})
            else:
                self._send_json(200, snapshot)
            return
        self._send_json(404, {"error": {"message": f"unknown path {path}"}})

    def do_POST(self) -> None:
        path = urllib.parse.urlparse(self.path).path
        # GET endpoints stay open for the status page and the System Monitor.
        # Every POST can spend the DeepSeek key or run a local model, so require
        # both the shared token and (optionally) an allow-listed board IP.
        if not self._client_allowed() or not self._authorized():
            self._reject_unauthorized()
            return
        body = self._read_body()
        if body is None:
            return
        if path == "/v1/tools/asr":
            self._handle_asr(path, body)
            return
        if path == "/v1/weather":
            self._handle_weather(body)
            return
        if path == "/v1/tts":
            self._handle_tts(body)
            return
        if path.startswith("/v1/"):
            self._handle_proxy(path, body)
            return
        self._send_json(404, {"error": {"message": f"unknown path {path}"}})

    def _handle_weather(self, body: bytes) -> None:
        location = ""
        try:
            payload = json.loads(body.decode("utf-8")) if body else {}
            if isinstance(payload, dict):
                location = str(payload.get("location") or "")
        except Exception:
            pass
        try:
            text = fetch_weather_text(location)
        except Exception as exc:
            print(f"Weather failed: {exc}")
            self._send_json(200, {"ok": False, "error": f"天气查询失败：{exc}"})
            return
        print(f"Weather: {text}")
        self._send_json(200, {"ok": True, "text": text})

    def _handle_tts(self, body: bytes) -> None:
        try:
            payload = json.loads(body.decode("utf-8"))
            if isinstance(payload, str):
                text = payload
                voice = self.config.tts_voice
            elif isinstance(payload, dict):
                text = str(payload.get("text") or "")
                voice = str(payload.get("voice") or self.config.tts_voice)
            else:
                raise ValueError("expected a JSON object or string")
        except Exception:
            # Allow plain text too, which is handy for curl/manual tests.
            text = body.decode("utf-8", "replace")
            voice = self.config.tts_voice
        if not text.strip():
            self._send_json(400, {"error": {"message": "empty TTS text"}})
            return
        use_miku = self.config.tts_mode in ("auto", "miku")
        started = time.perf_counter()
        try:
            wav, used_voice = synthesize_tts(
                text, voice or DEFAULT_TTS_VOICE, self.config.miku, use_miku
            )
        except Exception as exc:
            print(f"TTS failed after {(time.perf_counter() - started) * 1000:.0f} ms: {exc}")
            self._send_json(500, {"error": {"message": f"TTS failed: {exc}"}})
            return
        print(
            f"TTS [{used_voice}]: {text[:80]} "
            f"({(time.perf_counter() - started) * 1000:.0f} ms, {len(wav)} bytes)",
            flush=True,
        )
        self._send_bytes(
            200,
            wav,
            "audio/wav",
            {"X-TTS-Voice": used_voice},
        )

    def _handle_asr(self, path: str, body: bytes) -> None:
        mode = self.config.asr_mode
        local = self.config.local_asr
        if mode in ("auto", "local") and local.available():
            # In auto mode the first request may arrive while the model is still
            # downloading/loading. Prefer the fast cloud ASR then; the next
            # utterance can use the local model once it is warm.
            if (mode == "auto") and (not local.ready) and self.config.api_key:
                self._handle_proxy(path, body)
                return
            try:
                wav = extract_wav(body)
                if wav is None:
                    raise RuntimeError("no RIFF/WAVE data in the ASR request")
                wake_mode = (
                    self.headers.get("X-ASR-Mode") or ""
                ).strip().lower() == "wake"
                text = local.transcribe(wav, wake_mode=wake_mode)
                print(f"ASR [local]: {text}")
                self._send_json(200, {"text": text})
                return
            except Exception as exc:
                print(f"Local ASR failed: {exc}")
                if mode == "local":
                    self._send_json(
                        500, {"error": {"message": f"local ASR failed: {exc}"}}
                    )
                    return
                # auto: fall through to the cloud ASR proxy.
        if mode == "local":
            # --asr local promises no cloud uploads; never silently proxy to
            # DeepSeek just because faster-whisper is missing or failed to load.
            self._send_json(
                500,
                {
                    "error": {
                        "message": "local ASR is unavailable "
                                   "(pip install faster-whisper); cloud fallback is disabled"
                    }
                },
            )
            return
        if not self.config.api_key:
            self._send_json(
                500,
                {
                    "error": {
                        "message": "DeepSeek key is not configured on the PC agent and "
                                   "local ASR is unavailable (pip install faster-whisper)"
                    }
                },
            )
            return
        self._handle_proxy(path, body)

    def _handle_proxy(self, path: str, body: bytes) -> None:
        if not self.config.api_key:
            self._send_json(
                500,
                {"error": {"message": "DEEPSEEK_API_KEY is not configured on the PC agent"}},
            )
            return
        content_type = self.headers.get("Content-Type") or "application/octet-stream"
        if path.endswith("/chat/completions"):
            body = self._apply_chat_overrides(body)
        upstream = join_upstream(self.config.base_url, path)
        request = urllib.request.Request(
            upstream,
            data=body,
            method="POST",
            headers={
                "Authorization": f"Bearer {self.config.api_key}",
                "Content-Type": content_type,
                "Accept": "application/json",
                "User-Agent": "esp32-p4-pc-agent/1.0",
            },
        )
        started = time.perf_counter()
        try:
            with urllib.request.urlopen(request, timeout=self.config.upstream_timeout) as response:
                data = response.read()
                status = response.status
                response_type = response.headers.get("Content-Type", "application/json")
            elapsed_ms = (time.perf_counter() - started) * 1000.0
            if path.endswith("/chat/completions"):
                print(f"Chat upstream: {elapsed_ms:.0f} ms, status={status}, {len(data)} bytes", flush=True)
            if path.endswith("/tools/asr"):
                try:
                    text = json.loads(data.decode("utf-8")).get("text", "")
                    print(f"ASR [cloud]: {text!r} ({len(body)} bytes sent)")
                except Exception:
                    pass
        except urllib.error.HTTPError as exc:
            data = exc.read()
            status = exc.code
            response_type = exc.headers.get("Content-Type", "application/json")
            print(f"Upstream {status} for {path}: {data[:300]!r}")
        except Exception as exc:
            print(f"Upstream request failed for {path}: {exc}")
            self._send_json(502, {"error": {"message": f"upstream request failed: {exc}"}})
            return
        self._send_bytes(status, data, response_type)

    def _send_status_page(self) -> None:
        status = self._status_payload()
        addresses = local_ipv4_addresses()
        url_lines = "".join(
            f"<li>IP: <code>{html.escape(address)}</code>, port: <code>{status['http_port']}</code></li>"
            for address in addresses
        ) or (
            "<li><em>no LAN address detected</em></li>"
        )
        monitor_ready = "yes" if status["monitor_ready"] else "warming up"
        key_state = "configured" if status["deepseek_key"] else "not configured"
        body = f"""<!doctype html>
<html><head><meta charset="utf-8"><title>ESP32-P4 PC Agent</title>
<style>
body {{ font-family: system-ui, sans-serif; margin: 2rem; line-height: 1.5; color: #1f2937; }}
code {{ background: #f3f4f6; padding: 0.1rem 0.35rem; border-radius: 4px; }}
li {{ margin: 0.25rem 0; }}
</style></head><body>
<h1>ESP32-P4 PC Agent</h1>
<p>Status: <strong>running</strong>. Monitor: <strong>{monitor_ready}</strong>
({status['monitor_age_s'] if status['monitor_age_s'] is not None else '-'} s old).
DeepSeek key: <strong>{key_state}</strong>. ASR: <strong>{html.escape(str(status['asr']))}</strong>.
TTS: <strong>{html.escape(str(status['tts_voice']))}</strong>.
Model: <strong>{html.escape(str(status['model']))}</strong>.
Relay auth: <strong>{'on' if status['relay_auth'] else 'off'}</strong>.</p>
<h2>Device IP and port</h2>
<p>Open <em>AI 语音助手 → 设置</em> (or the System Monitor's 设置 button) and enter
the IP and port of one of these:</p>
<ul>{url_lines}</ul>
<p>The board only stores the server IP/port. The model, API key, ASR backend and
optional system prompt are configured here on the PC.</p>
<h2>Endpoints</h2>
<ul>
<li><code>GET /monitor</code> — PC health JSON for the System Monitor</li>
<li><code>GET /v1/config</code> — model/ASR settings currently served</li>
<li><code>POST /v1/tools/asr</code> — WAV speech recognition (bearer token required)</li>
<li><code>POST /v1/chat/completions</code> — DeepSeek chat proxy (bearer token required)</li>
<li><code>POST /v1/tts</code> - local Miku / SAPI speech synthesis (16 kHz WAV, bearer token required)</li>
</ul>
<h2>Notes</h2>
<p>If the board cannot connect, allow Python through Windows Firewall on the
private network (TCP port {status['http_port']}).</p>
</body></html>"""
        self._send_bytes(200, body.encode("utf-8"), "text/html; charset=utf-8")


class Sampler:
    """Builds the JSON snapshot once per interval and keeps the latest copy."""

    def __init__(self, args: argparse.Namespace):
        self.args = args
        self.lhm = LibreHardwareMonitorReader(
            args.lhm_url, min_interval=max(args.interval * 1.5, 1.0)
        )
        self.wmi = WmiThermalReader()
        self.last_net = psutil.net_io_counters()
        self.last_time = time.monotonic()
        self.last_disk_io = psutil.disk_io_counters()
        self.lock = threading.Lock()
        self.latest: dict | None = None
        self.latest_monotonic = 0.0
        psutil.cpu_percent(interval=None)

    def sample(self) -> dict:
        now = time.monotonic()
        elapsed = max(now - self.last_time, 1e-3)
        net = psutil.net_io_counters()
        net_down = (net.bytes_recv - self.last_net.bytes_recv) * 8.0 / elapsed / 1_000_000.0
        net_up = (net.bytes_sent - self.last_net.bytes_sent) * 8.0 / elapsed / 1_000_000.0
        self.last_net = net
        self.last_time = now

        try:
            disk_io = psutil.disk_io_counters()
        except Exception:
            disk_io = None
        disk_read = 0.0
        disk_write = 0.0
        if disk_io is not None and self.last_disk_io is not None:
            disk_read = max(disk_io.read_bytes - self.last_disk_io.read_bytes, 0) / elapsed / (
                1024.0 * 1024.0
            )
            disk_write = max(disk_io.write_bytes - self.last_disk_io.write_bytes, 0) / elapsed / (
                1024.0 * 1024.0
            )
        self.last_disk_io = disk_io

        cpu_temp, gpu_temp = self.lhm.read()
        if cpu_temp is None:
            cpu_temp = read_psutil_temperature()
        if cpu_temp is None:
            cpu_temp = self.wmi.read()
        if gpu_temp is None:
            gpu_temp = read_gpu_temp()

        memory = psutil.virtual_memory()
        volumes = read_disks(self.args.disk)
        disk_used = sum(float(v["used"]) for v in volumes)
        disk_total = sum(float(v["total"]) for v in volumes)
        gpu_util, gpu_mem_used, gpu_mem_total = read_gpu()

        payload = {
            "cpu": round(psutil.cpu_percent(interval=None), 1),
            "mem_used": round(memory.used / (1024.0 * 1024.0), 1),
            "mem_total": round(memory.total / (1024.0 * 1024.0), 1),
            "mem_pct": round(memory.percent, 1),
            "disk_used": round(disk_used / (1024.0 * 1024.0 * 1024.0), 1),
            "disk_total": round(disk_total / (1024.0 * 1024.0 * 1024.0), 1),
            "disk_count": len(volumes[:6]),
            "gpu_util": round(gpu_util, 1),
            "gpu_mem_used": round(gpu_mem_used, 1),
            "gpu_mem_total": round(gpu_mem_total, 1),
            "cpu_temp": round(cpu_temp, 1) if cpu_temp is not None else -1,
            "gpu_temp": round(gpu_temp, 1) if gpu_temp is not None else -1,
            "net_down": round(net_down, 2),
            "net_up": round(net_up, 2),
            "disk_read": round(disk_read, 2),
            "disk_write": round(disk_write, 2),
        }
        for index, volume in enumerate(volumes[:6]):
            payload[f"disk{index}_pct"] = round(float(volume["pct"]), 1)
            payload[f"disk{index}_name"] = str(volume["name"])

        with self.lock:
            self.latest = payload
            self.latest_monotonic = time.monotonic()
        return payload

    def status(self) -> tuple[dict | None, float, float]:
        with self.lock:
            snapshot = dict(self.latest) if self.latest is not None else None
            sampled_at = self.latest_monotonic
        age = (time.monotonic() - sampled_at) if sampled_at else 0.0
        return snapshot, sampled_at, age


def start_http_server(
    args: argparse.Namespace, sampler: Sampler, config: AgentConfig
) -> AgentHTTPServer:
    server = AgentHTTPServer((args.http_host, args.http_port), AgentRequestHandler)
    server.sampler = sampler
    server.config = config
    thread = threading.Thread(target=server.serve_forever, name="pc-agent-http", daemon=True)
    thread.start()
    return server


def main() -> None:
    parser = argparse.ArgumentParser(description="ESP32-P4 PC monitor and AI relay agent")
    parser.add_argument(
        "--host",
        default="255.255.255.255",
        help="UDP target: board IP, directed broadcast (e.g. 192.168.1.255) or 255.255.255.255",
    )
    parser.add_argument("--port", type=int, default=9999, help="UDP port used by the monitor app")
    parser.add_argument("--interval", type=float, default=1.0)
    parser.add_argument("--no-udp", action="store_true", help="do not send the legacy UDP broadcast")
    parser.add_argument(
        "--disk",
        default="C:\\" if sys.platform.startswith("win") else "/",
        help="fallback filesystem when no fixed volumes are reported",
    )
    parser.add_argument(
        "--lhm-url",
        default=LHM_DEFAULT_URL,
        help="LibreHardwareMonitor data.json URL (empty string disables it)",
    )
    parser.add_argument(
        "--check-temps",
        action="store_true",
        help="print the detected CPU/GPU temperatures and exit",
    )
    parser.add_argument("--http-host", default="0.0.0.0", help="HTTP bind address")
    parser.add_argument(
        "--http-port", type=int, default=DEFAULT_HTTP_PORT, help="HTTP port used by the board"
    )
    parser.add_argument(
        "--relay-token",
        default=os.environ.get("PC_AGENT_TOKEN", DEFAULT_RELAY_TOKEN),
        help="shared bearer token required by POST /v1/* (default: local; empty disables auth)",
    )
    parser.add_argument(
        "--allow-client",
        action="append",
        default=[],
        metavar="IP",
        help="only accept POST requests from this board IP (repeatable)",
    )
    parser.add_argument(
        "--base-url",
        default=DEFAULT_DEEPSEEK_BASE,
        help="upstream AI base URL (DeepSeek by default)",
    )
    parser.add_argument(
        "--model",
        default=DEFAULT_MODEL,
        help="model name used for chat completions (server-side, not on the board)",
    )
    parser.add_argument(
        "--system-prompt",
        default="",
        help="optional extra system prompt appended on the PC; empty keeps only the board prompt",
    )
    parser.add_argument(
        "--tts",
        choices=("auto", "miku", "sapi"),
        default="auto",
        help="TTS backend: auto prefers local Miku, sapi forces Windows SAPI",
    )
    parser.add_argument(
        "--tts-voice",
        default=DEFAULT_TTS_VOICE,
        help="Windows SAPI voice used when the Miku backend is unavailable",
    )
    parser.add_argument(
        "--miku-ref",
        default=DEFAULT_MIKU_REF,
        help=f"Miku reference WAV for GSV-TTS-Lite (default: {DEFAULT_MIKU_REF})",
    )
    parser.add_argument(
        "--miku-prompt",
        default=DEFAULT_MIKU_PROMPT,
        help="transcript of the Miku reference clip",
    )
    parser.add_argument(
        "--miku-models",
        default=DEFAULT_MIKU_MODELS,
        help=f"GSV-TTS-Lite pretrained model directory (default: {DEFAULT_MIKU_MODELS})",
    )
    parser.add_argument(
        "--miku-gpt",
        default=DEFAULT_MIKU_GPT,
        help=f"optional fine-tuned GPT checkpoint (default: {DEFAULT_MIKU_GPT})",
    )
    parser.add_argument(
        "--miku-sovits",
        default=DEFAULT_MIKU_SOVITS,
        help=f"optional fine-tuned SoVITS checkpoint (default: {DEFAULT_MIKU_SOVITS})",
    )
    parser.add_argument(
        "--miku-device",
        default="cuda",
        help="GSV-TTS-Lite device: cuda or cpu",
    )
    parser.add_argument(
        "--api-key",
        default="",
        help="DeepSeek API key; can also use DEEPSEEK_API_KEY or deepseek_key.txt",
    )
    parser.add_argument(
        "--api-key-file",
        default="",
        help="file with the DeepSeek API key (default: deepseek_key.txt next to this script)",
    )
    parser.add_argument(
        "--asr",
        choices=("auto", "local", "deepseek"),
        default="local",
        help="ASR backend: local faster-whisper (default), DeepSeek, or auto",
    )
    parser.add_argument(
        "--asr-model",
        default=DEFAULT_ASR_MODEL,
        help=f"faster-whisper model name or local path (default: {DEFAULT_ASR_MODEL})",
    )
    parser.add_argument(
        "--wake-asr-model",
        default=DEFAULT_WAKE_ASR_MODEL,
        help=(
            "fast English faster-whisper model/path used only for silent wake "
            "verification; use 'same' to reuse --asr-model "
            f"(default: {DEFAULT_WAKE_ASR_MODEL})"
        ),
    )
    parser.add_argument(
        "--asr-language",
        default="auto",
        help="ASR language code (default: auto for Chinese + Japanese; use zh/ja to force one)",
    )
    parser.add_argument(
        "--asr-device", default="cuda", help="faster-whisper device: auto, cpu, cuda"
    )
    parser.add_argument(
        "--asr-compute-type",
        default="int8_float16",
        help="faster-whisper compute type: int8, int8_float16, float16, float32",
    )
    parser.add_argument(
        "--upstream-timeout",
        type=float,
        default=120.0,
        help="seconds to wait for the upstream AI API",
    )
    args = parser.parse_args()

    if args.check_temps:
        lhm = LibreHardwareMonitorReader(args.lhm_url, min_interval=max(args.interval * 1.5, 1.0))
        wmi_thermal = WmiThermalReader()
        cpu_temp, gpu_temp = lhm.read()
        if cpu_temp is None:
            cpu_temp = read_psutil_temperature()
        if cpu_temp is None:
            cpu_temp = wmi_thermal.read()
        if gpu_temp is None:
            gpu_temp = read_gpu_temp()
        cpu_text = f"{cpu_temp:.1f} C" if cpu_temp is not None else "unavailable"
        gpu_text = f"{gpu_temp:.1f} C" if gpu_temp is not None else "unavailable"
        print(f"CPU temperature: {cpu_text}")
        print(f"GPU temperature: {gpu_text}")
        if wmi_thermal.last_error:
            print(f"thermal zone error: {wmi_thermal.last_error}")
        return

    api_key = resolve_api_key(args)
    local_asr = LocalASR(
        args.asr_model,
        args.asr_device,
        args.asr_compute_type,
        args.asr_language,
        wake_model_name=args.wake_asr_model,
    )
    miku_tts = MikuTTS(
        args.miku_ref,
        args.miku_prompt,
        args.miku_models,
        args.miku_device,
        enabled=args.tts != "sapi",
        gpt_model=args.miku_gpt,
        sovits_model=args.miku_sovits,
    )
    config = AgentConfig(args, api_key, local_asr, miku_tts)
    sampler = Sampler(args)
    if args.asr in ("auto", "local"):
        if args.tts in ("auto", "miku"):
            local_asr.prewarm_event = miku_tts.prewarm_done
        local_asr.preload_async()
    if args.tts in ("auto", "miku"):
        miku_tts.preload_async()

    try:
        server = start_http_server(args, sampler, config)
    except OSError as exc:
        print(f"Failed to bind HTTP {args.http_host}:{args.http_port}: {exc}")
        print("Another agent may already be running; choose another --http-port.")
        return

    print("ESP32-P4 PC agent")
    print(f"  HTTP: 0.0.0.0:{args.http_port}  (monitor + AI relay)")
    print(f"  AI upstream: {config.base_url}  model={config.model}  (DeepSeek key: "
          f"{'configured' if api_key else 'NOT configured'})")
    print(f"  ASR: {config.asr_mode} -> {local_asr.describe() if args.asr != 'deepseek' else 'deepseek'}")
    if config.system_prompt:
        print("  system prompt: extra prompt appended on the PC")
    if args.tts in ("auto", "miku") and miku_tts.available():
        print(
            f"  TTS: Miku via GSV-TTS-Lite -> POST /v1/tts "
            f"(ref={args.miku_ref}, SAPI fallback={config.tts_voice or DEFAULT_TTS_VOICE})"
        )
    else:
        print(f"  TTS: Windows SAPI voice={config.tts_voice or DEFAULT_TTS_VOICE} -> POST /v1/tts")
    addresses = local_ipv4_addresses()
    for address in addresses:
        print(f"  device address: {address}  port: {args.http_port}")
    if not addresses:
        print("  device address: (no LAN address detected; check the Wi-Fi/Ethernet connection)")
    print("  On the board: AI 语音助手 > 设置 > 服务器 IP/端口 = the address above")
    print("  The board only needs IP + port; model/key/ASR are configured here")
    print(f"  Windows firewall: allow Python on private networks (TCP {args.http_port})")

    sock = None
    target = (args.host, args.port)
    if not args.no_udp:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        print(f"  UDP: sending to {args.host}:{args.port} every {args.interval:.1f}s")
    print(f"  temperatures: LibreHardwareMonitor at {args.lhm_url or '(disabled)'}")
    if sampler.wmi.available:
        probe = sampler.wmi.read()
        if probe is not None:
            print(f"  temperatures: ACPI thermal zone probe -> {probe:.1f} C")
        else:
            print("  temperatures: ACPI thermal zone probe -> unavailable (CPU temperature stays '--')")

    try:
        while True:
            time.sleep(args.interval)
            payload = sampler.sample()
            if sock is not None:
                sock.sendto(json.dumps(payload).encode("utf-8"), target)

            worst_disk = max(
                (float(payload.get(f"disk{i}_pct", 0.0)) for i in range(payload["disk_count"])),
                default=0.0,
            )
            cpu_temp = payload["cpu_temp"] if payload["cpu_temp"] >= 0 else None
            gpu_temp = payload["gpu_temp"] if payload["gpu_temp"] >= 0 else None
            source = "" if cpu_temp is None else (" [LHM]" if sampler.lhm.available else "")
            print(
                f"\rCPU {payload['cpu']:5.1f}%  MEM {payload['mem_pct']:5.1f}%  "
                f"DISK {worst_disk:5.1f}% ({payload['disk_count']})  "
                f"GPU {payload['gpu_util']:5.1f}%  "
                f"TEMP CPU {format_temp(cpu_temp)}C / GPU {format_temp(gpu_temp)}C{source:<6} "
                f"NET {payload['net_down']:6.2f}/{payload['net_up']:6.2f} Mb/s  "
                f"IO {payload['disk_read']:5.2f}/{payload['disk_write']:5.2f} MB/s",
                end="",
                flush=True,
            )
    except KeyboardInterrupt:
        print("\nstopped")
    finally:
        if sock is not None:
            sock.close()
        server.shutdown()
        server.server_close()


if __name__ == "__main__":
    main()
