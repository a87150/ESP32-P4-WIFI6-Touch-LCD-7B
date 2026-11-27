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

try:
    import psutil
except ImportError:  # pragma: no cover - friendly hint for end users
    sys.exit("psutil is required: run `pip install psutil` and retry.")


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
DEFAULT_DEEPSEEK_BASE = "https://api.deepseek.com"
DEFAULT_MODEL = "deepseek-flash"
DEFAULT_TTS_VOICE = "Microsoft Huihui Desktop"
MAX_REQUEST_BYTES = 32 * 1024 * 1024
MAX_TTS_CHARS = 500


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
        creationflags = getattr(subprocess, "CREATE_NO_WINDOW", 0)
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
                creationflags=creationflags,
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


class LocalASR:
    """Optional faster-whisper backend. Falls back to the DeepSeek ASR proxy."""

    def __init__(self, model_name: str, device: str, compute_type: str, language: str):
        self.model_name = model_name
        self.device = device
        self.compute_type = compute_type
        self.language = language
        self.model = None
        self.ready = False
        self.lock = threading.Lock()
        self._import_error: str | None = None
        self._checked = False
        self._warned = False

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
            with self.lock:
                self._ensure_model()
            self.ready = True
            print(f"Local ASR ready: {self.model_name} ({self.device}, {self.compute_type})")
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

    def transcribe(self, wav_bytes: bytes) -> str:
        # One device sends one utterance at a time. Serializing also protects
        # the model while the preload thread is still loading it.
        with self.lock:
            model = self._ensure_model()
            self.ready = True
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
            segments, _info = model.transcribe(
                audio,
                language=self.language,
                vad_filter=False,
                beam_size=5,
                temperature=0.0,
                condition_on_previous_text=False,
            )
            return "".join(segment.text for segment in segments).strip()

    def describe(self) -> str:
        if not self.available():
            return "deepseek (local unavailable)"
        return f"local {self.model_name}" + ("" if self.ready else " (warming up)")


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
            if self._import_error:
                print(f"Miku TTS unavailable: {self._import_error}")
            return
        threading.Thread(target=self._preload, name="pc-agent-miku", daemon=True).start()

    def _preload(self) -> None:
        try:
            with self.lock:
                engine = self._ensure_engine()
                # Warm up the fine-tuned weights and the Chinese reference so
                # the first real reply does not pay the 8-10 s setup cost.
                self._infer_locked(engine, "你好，我是初音未来。", check_duration=False)
            self.ready = True
            print(f"Miku TTS ready: {self.ref_audio} (device={self.device})")
        except Exception as exc:
            self._load_error = str(exc)
            print(f"Miku TTS preload failed: {exc}")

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
        from gsv_tts import TTS

        if self.gpt_model and self.sovits_model:
            self._patch_v2_loader()
        self.engine = TTS(models_dir=self.models_dir, device=self.device)
        return self.engine

    def _infer_locked(self, engine, text: str, check_duration: bool = True):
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
                    text_language="zh",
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
        if check_duration and duration < 0.10 * max(1, spoken_chars):
            raise ValueError(
                f"Miku output is implausibly short ({duration:.2f}s for {spoken_chars} chars)"
            )
        return audio, sample_rate

    def synthesize(self, text: str) -> bytes:
        text = text.strip()
        if not text:
            raise ValueError("empty TTS text")
        with self.lock:
            engine = self._ensure_engine()
            audio, sample_rate = self._infer_locked(engine, text)
            self.ready = True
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
    if (
        use_miku
        and miku is not None
        and miku.available()
        and miku.ready
        and len(text) <= MIKU_MAX_CHARS
    ):
        try:
            return miku.synthesize(text), MIKU_VOICE_NAME
        except Exception as exc:
            print(f"Miku TTS failed; falling back to SAPI: {exc}")
    return synthesize_wav(text, voice), voice or DEFAULT_TTS_VOICE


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
            return miku.describe(), MIKU_VOICE_NAME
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
        try:
            wav, used_voice = synthesize_tts(
                text, voice or DEFAULT_TTS_VOICE, self.config.miku, use_miku
            )
        except Exception as exc:
            print(f"TTS failed: {exc}")
            self._send_json(500, {"error": {"message": f"TTS failed: {exc}"}})
            return
        print(f"TTS [{used_voice}]: {text[:80]}")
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
                text = local.transcribe(wav)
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
        try:
            with urllib.request.urlopen(request, timeout=self.config.upstream_timeout) as response:
                data = response.read()
                status = response.status
                response_type = response.headers.get("Content-Type", "application/json")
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
Model: <strong>{html.escape(str(status['model']))}</strong>.</p>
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
<li><code>POST /v1/tools/asr</code> — WAV speech recognition</li>
<li><code>POST /v1/chat/completions</code> — DeepSeek chat proxy</li>
<li><code>POST /v1/tts</code> - local Miku / SAPI speech synthesis (16 kHz WAV)</li>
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
    parser.add_argument("--asr-language", default="zh", help="ASR language code")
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
        args.asr_model, args.asr_device, args.asr_compute_type, args.asr_language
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
