#!/usr/bin/env python3
"""Train a small "Hi Miku" keyword spotter and export it as C++ arrays.

The board no longer uses WakeNet for the custom wake word.  Instead it runs a
tiny log-mel CNN on the AFE's direct 16 kHz mono stream.  This script builds a
synthetic training set from the local Windows SAPI voices and the PC agent's
Miku TTS endpoint, trains the CNN, and writes the weights used by
``miku_kws.cpp``.

The model is intentionally small: 12/20/20 convolution channels, global
average pooling, and a 48-unit dense layer.  Inference is a few million MACs
per 200 ms, which leaves plenty of CPU for the rest of the firmware.

Usage (from the repository root, with the PC agent running for Miku samples):

    python firmware/brookesia_master/products/system_monitor/tools/train_miku_kws.py

Outputs:
    firmware/brookesia_master/service/agent/brookesia_agent_deepseek/src/miku_kws_model.cpp
    firmware/brookesia_master/service/agent/brookesia_agent_deepseek/src/miku_kws_model.hpp
    build/miku_kws/report.txt
"""

from __future__ import annotations

import argparse
import json
import math
import os
import random
import shutil
import sys
import time
import urllib.request
from pathlib import Path

import numpy as np
import soundfile as sf

try:
    import torch
    import torch.nn as nn
    import torch.nn.functional as F
except Exception as exc:  # pragma: no cover - clear message on a bare machine
    raise SystemExit(f"PyTorch is required: {exc}")

try:
    import librosa
except Exception as exc:  # pragma: no cover
    raise SystemExit(f"librosa is required: {exc}")


# ---------------------------------------------------------------------------
# Audio / model constants.  These must match miku_kws.cpp exactly.
# ---------------------------------------------------------------------------
SAMPLE_RATE = 16000
WIN = 400          # 25 ms
HOP = 160          # 10 ms
N_FFT = 512
N_MELS = 40
N_FRAMES = 80      # 0.8 s of context
FMIN = 20.0
FMAX = 7600.0
WINDOW_SAMPLES = SAMPLE_RATE  # 1.0 s ring-buffer window

REPO_ROOT = Path(__file__).resolve().parents[5]
OUT_DIR = REPO_ROOT / "firmware/brookesia_master/service/agent/brookesia_agent_deepseek/src"
WORK_DIR = REPO_ROOT / "build/miku_kws"
TTS_DIR = WORK_DIR / "tts"
CACHE_DIR = WORK_DIR / "cache"

VOICE_NAMES = [
    "Microsoft Zira Desktop",
    "Microsoft Haruka Desktop",
    "Microsoft Huihui Desktop",
]

POSITIVE_TEXTS = [
    "Hi Miku",
    "Hi, Miku",
    "Hi Miku!",
    "Hi Miku.",
    "Hi Miku?",
    "嗨米库",
    "嗨，米库",
]

# Hard negatives are words/phrases that share phones with "Hi Miku".  The
# model must not wake on these.
HARD_NEGATIVE_TEXTS = [
    "Hi",
    "Miku",
    "Hi Mike",
    "Hi Micro",
    "Hi Milk",
    "Hi Micah",
    "Hi Mickey",
    "Hi Mimi",
    "Hi Mia",
    "Hi Mark",
    "Hi Mac",
    "Hi Mic",
    "Hi Muk",
    "Hi Me too",
    "Hi Meeku",
    "Hi Nico",
    "Hey Miku",
    "Hello Miku",
    "I am Miku",
    "Miku Miku",
    "Miku, hello",
    "小爱同学",
    "你好小爱",
    "嗨小爱",
    "米库",
    "初音未来",
    "你好",
    "嗨",
    "Hey",
    "Hello",
    "Okay",
    "Hi there",
    "Hi Mikey",
    "Hi Michelle",
    "Hi Michael",
    "Hi Microphone",
]

NEGATIVE_TEXTS = [
    "今天天气怎么样",
    "现在几点了",
    "请帮我打开设置",
    "把音量调大一点",
    "我想听一首歌",
    "北京明天会下雨吗",
    "这个屏幕真漂亮",
    "请介绍一下你自己",
    "我有点累了",
    "我们开始吧",
    "打开相册",
    "播放音乐",
    "今天星期几",
    "你能听到我说话吗",
    "请再说一遍",
    "声音小一点",
    "屏幕太亮了",
    "我饿了",
    "我想回家",
    "这个东西多少钱",
    "请帮我查一下天气",
    "上海今天热不热",
    "我想看视频",
    "把亮度调到一半",
    "你好呀",
    "早上好",
    "晚上好",
    "再见",
    "谢谢",
    "不用了",
    "退出",
    "停止",
    "请稍等",
    "好的没问题",
    "What time is it",
    "How is the weather today",
    "Please open the settings",
    "Turn up the volume",
    "Play some music",
    "Tell me a story",
    "Good morning",
    "Good evening",
    "Thank you",
    "See you later",
    "Stop listening",
    "Never mind",
    "That sounds good",
    "Can you hear me",
    "What is your name",
    "I am tired",
    "Let us begin",
    "The screen is too bright",
    "Please say that again",
    "こんにちは",
    "おはようございます",
    "ありがとう",
    "さようなら",
    "今日の天気は",
    "音楽を再生して",
    "音量を上げて",
]


# ---------------------------------------------------------------------------
# TTS generation
# ---------------------------------------------------------------------------
def sapi_available() -> bool:
    try:
        import win32com.client  # noqa: F401
        return True
    except Exception:
        return False


def synthesize_sapi(text: str, path: Path, voice_name: str, rate: int) -> bool:
    """Render one clip with Windows SAPI.  Returns False when unavailable."""
    try:
        import win32com.client
    except Exception:
        return False

    voice = win32com.client.Dispatch("SAPI.SpVoice")
    stream = win32com.client.Dispatch("SAPI.SpFileStream")
    try:
        voices = voice.GetVoices()
        selected = None
        for i in range(voices.Count):
            item = voices.Item(i)
            # SAPI descriptions include the language, e.g.
            # "Microsoft Zira Desktop - English (United States)".
            if item.GetDescription().startswith(voice_name):
                selected = item
                break
        if selected is None:
            print(f"  voice not found: {voice_name}")
            return False
        voice.Voice = selected
        voice.Rate = max(-10, min(10, rate))
        voice.Volume = 100
        path.parent.mkdir(parents=True, exist_ok=True)
        stream.Open(str(path), 3, False)  # SSFMCreateForWrite
        voice.AudioOutputStream = stream
        voice.Speak(text)
        stream.Close()
        return path.exists() and path.stat().st_size > 100
    except Exception as exc:
        print(f"  SAPI failed: {exc}")
        try:
            stream.Close()
        except Exception:
            pass
        return False


def synthesize_miku(text: str, path: Path, endpoint: str) -> bool:
    """Ask the already-running PC agent for a Miku clip."""
    path.parent.mkdir(parents=True, exist_ok=True)
    body = json.dumps({"text": text}).encode("utf-8")
    token = os.environ.get("PC_AGENT_TOKEN", "local").strip() or "local"
    req = urllib.request.Request(
        endpoint,
        data=body,
        headers={
            "Content-Type": "application/json",
            "Authorization": f"Bearer {token}",
        },
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=90) as response:
            data = response.read()
        if len(data) < 100:
            return False
        path.write_bytes(data)
        return True
    except Exception as exc:
        print(f"  Miku TTS failed for {text!r}: {exc}")
        return False


def generate_tts(force: bool = False) -> list[dict]:
    """Create a pool of TTS clips and return a manifest."""
    manifest_path = WORK_DIR / "manifest.json"
    if manifest_path.exists() and not force:
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            if manifest.get("version") == 5 and all(Path(x["path"]).exists() for x in manifest["clips"]):
                print(f"Reusing {len(manifest['clips'])} cached TTS clips")
                return manifest["clips"]
        except Exception:
            pass

    if TTS_DIR.exists():
        shutil.rmtree(TTS_DIR)
    TTS_DIR.mkdir(parents=True, exist_ok=True)

    clips: list[dict] = []
    sapi_ok = sapi_available()
    if not sapi_ok:
        print("WARNING: pywin32/SAPI is unavailable; using Miku TTS only")

    if sapi_ok:
        for voice in VOICE_NAMES:
            print(f"SAPI voice: {voice}")
            # Positives: every phrase at several speaking rates.
            for pi, text in enumerate(POSITIVE_TEXTS):
                for rate in (-6, -4, -2, 0, 2, 4, 6):
                    path = TTS_DIR / f"pos_{voice.split()[1].lower()}_{pi}_{rate:+d}.wav"
                    if synthesize_sapi(text, path, voice, rate):
                        clips.append({"path": str(path), "label": 1, "text": text, "voice": voice})
            # Hard negatives.
            for ni, text in enumerate(HARD_NEGATIVE_TEXTS):
                for rate in (-2, 0, 2):
                    path = TTS_DIR / f"hard_{voice.split()[1].lower()}_{ni}_{rate:+d}.wav"
                    if synthesize_sapi(text, path, voice, rate):
                        clips.append({"path": str(path), "label": 0, "text": text, "voice": voice})
            # General negatives.
            for ni, text in enumerate(NEGATIVE_TEXTS):
                path = TTS_DIR / f"neg_{voice.split()[1].lower()}_{ni}.wav"
                rate = random.choice((-3, -1, 0, 1, 3))
                if synthesize_sapi(text, path, voice, rate):
                    clips.append({"path": str(path), "label": 0, "text": text, "voice": voice})

    # Miku clips are especially valuable: the device's own voice may be
    # audible through the speaker and must not self-trigger.
    endpoint = "http://127.0.0.1:8787/v1/tts"
    miku_texts = ["Hi Miku", "Hi, Miku", "Hi Miku!", "Hi Miku.", "Hi Miku?", "嗨米库", "嗨，米库"]
    print("Miku TTS:")
    for i, text in enumerate(miku_texts):
        path = TTS_DIR / f"miku_pos_{i}.wav"
        if synthesize_miku(text, path, endpoint):
            clips.append({"path": str(path), "label": 1, "text": text, "voice": "Miku"})
    for i, text in enumerate(HARD_NEGATIVE_TEXTS[:20]):
        path = TTS_DIR / f"miku_hard_{i}.wav"
        if synthesize_miku(text, path, endpoint):
            clips.append({"path": str(path), "label": 0, "text": text, "voice": "Miku"})

    if not clips:
        raise SystemExit("No TTS clips were generated. Check SAPI and the PC agent.")

    # Do not let a single giant clip dominate.  Keep the manifest but report.
    manifest_path.write_text(
        json.dumps({"version": 5, "clips": clips}, ensure_ascii=False, indent=2),
        encoding="utf-8",
    )
    print(f"Generated {len(clips)} TTS clips in {TTS_DIR}")
    return clips


# ---------------------------------------------------------------------------
# Features
# ---------------------------------------------------------------------------
def load_wav(path: Path) -> np.ndarray:
    audio, sr = sf.read(str(path), dtype="float32", always_2d=False)
    if audio.ndim > 1:
        audio = audio.mean(axis=1)
    if sr != SAMPLE_RATE:
        audio = librosa.resample(audio, orig_sr=sr, target_sr=SAMPLE_RATE)
    audio = np.asarray(audio, dtype=np.float32)
    # Remove the long silences SAPI leaves at the ends.  This makes the
    # positive keyword occupy a predictable part of the 1 s window.
    if audio.size > SAMPLE_RATE // 4:
        trimmed, _ = librosa.effects.trim(audio, top_db=35)
        if trimmed.size > SAMPLE_RATE // 10:
            audio = trimmed
    # Remove DC and normalize peak conservatively.  The CNN input is
    # per-window standardized, so this mainly prevents clipping.
    audio = audio - float(np.mean(audio))
    peak = float(np.max(np.abs(audio))) if audio.size else 0.0
    if peak > 0.95:
        audio = audio * (0.95 / peak)
    return audio


def build_mel_filters() -> np.ndarray:
    # librosa returns (n_mels, n_fft//2+1) with Slaney normalization.
    mel = librosa.filters.mel(
        sr=SAMPLE_RATE,
        n_fft=N_FFT,
        n_mels=N_MELS,
        fmin=FMIN,
        fmax=FMAX,
        htk=False,
        norm="slaney",
    )
    return mel.astype(np.float32)


def logmel_from_wav(wav: np.ndarray, mel_filters: np.ndarray, hann: np.ndarray) -> np.ndarray:
    if len(wav) < WIN:
        wav = np.pad(wav, (0, WIN - len(wav)))
    # Same frame selection as C: use the last N_FRAMES of all full frames.
    total = 1 + (len(wav) - WIN) // HOP
    if total < N_FRAMES:
        wav = np.pad(wav, (0, (N_FRAMES - total) * HOP + WIN - len(wav)))
        total = 1 + (len(wav) - WIN) // HOP
    starts = [(total - N_FRAMES + i) * HOP for i in range(N_FRAMES)]
    frames = np.stack([wav[s:s + WIN] * hann for s in starts]).astype(np.float32)
    spec = np.fft.rfft(frames, n=N_FFT, axis=1)
    power = (spec.real ** 2 + spec.imag ** 2).astype(np.float32)
    mel = power @ mel_filters.T
    logmel = np.log(mel + 1e-6).astype(np.float32)
    mean = float(logmel.mean())
    std = float(logmel.std())
    # The C runtime stores mel-major [N_MELS][N_FRAMES], matching a
    # [1, 1, height=mel, width=time] convolution input.
    return (((logmel - mean) / (std + 1e-5)).T).astype(np.float32)


def random_noise(n: int, kind: str) -> np.ndarray:
    rng = np.random.default_rng()
    if kind == "white":
        x = rng.standard_normal(n)
    elif kind == "pink":
        white = rng.standard_normal(n)
        # Simple 1/f shaping via cumulative sum of white noise.
        x = np.cumsum(white)
        x = x - np.linspace(x[0], x[-1], n)
    else:
        white = rng.standard_normal(n)
        x = np.cumsum(np.cumsum(white))
        x = x - np.linspace(x[0], x[-1], n)
    x = x.astype(np.float32)
    peak = float(np.max(np.abs(x))) or 1.0
    return x / peak


def add_noise(signal: np.ndarray, noise: np.ndarray, snr_db: float) -> np.ndarray:
    sig_power = float(np.mean(signal ** 2)) + 1e-9
    noise_power = float(np.mean(noise ** 2)) + 1e-9
    target_noise = sig_power / (10.0 ** (snr_db / 10.0))
    return signal + noise * math.sqrt(target_noise / noise_power)


def make_example(
    clip: np.ndarray,
    positive: bool,
    mel_filters: np.ndarray,
    hann: np.ndarray,
    negative_pool: list[np.ndarray],
) -> np.ndarray:
    rng = np.random.default_rng()

    # Speed / pitch perturbation.  Resampling changes both, which is a strong
    # augmentation for a synthetic TTS-only dataset.
    speed = rng.uniform(0.90, 1.10)
    if abs(speed - 1.0) > 0.01:
        new_len = max(WIN, int(len(clip) / speed))
        clip = librosa.resample(clip, orig_sr=SAMPLE_RATE, target_sr=int(SAMPLE_RATE * new_len / len(clip)))

    # Random gain.
    clip = clip * rng.uniform(0.5, 1.5)

    buf = np.zeros(WINDOW_SAMPLES, dtype=np.float32)
    if positive:
        # Keep the whole keyword inside the window, with a little context.
        max_len = int(0.92 * WINDOW_SAMPLES)
        if len(clip) > max_len:
            clip = clip[:max_len]
        offset = int(rng.integers(0, WINDOW_SAMPLES - len(clip) + 1))
        buf[offset:offset + len(clip)] = clip
    else:
        if len(clip) >= WINDOW_SAMPLES:
            start = int(rng.integers(0, len(clip) - WINDOW_SAMPLES + 1))
            buf[:] = clip[start:start + WINDOW_SAMPLES]
        else:
            offset = int(rng.integers(0, WINDOW_SAMPLES - len(clip) + 1))
            buf[offset:offset + len(clip)] = clip

    # Background noise.
    if rng.random() < 0.70:
        noise = random_noise(WINDOW_SAMPLES, rng.choice(["white", "pink", "brown"]))
        buf = add_noise(buf, noise, float(rng.uniform(6.0, 30.0)))

    # Occasionally add a competing speaker at a low level.
    if negative_pool and rng.random() < 0.20:
        other = negative_pool[int(rng.integers(0, len(negative_pool)))]
        if len(other) > WINDOW_SAMPLES:
            start = int(rng.integers(0, len(other) - WINDOW_SAMPLES))
            other = other[start:start + WINDOW_SAMPLES]
        else:
            other = np.pad(other, (0, WINDOW_SAMPLES - len(other)))
        buf = add_noise(buf, other, float(rng.uniform(12.0, 26.0)))

    # Light reverb: convolve with a short exponentially-decaying impulse.
    if rng.random() < 0.20:
        length = int(rng.integers(80, 400))
        ir = rng.standard_normal(length) * np.exp(-np.arange(length) / (length / 3.0))
        ir[0] = 1.0
        ir = ir / np.max(np.abs(ir))
        buf = np.convolve(buf, ir, mode="same").astype(np.float32)

    # Random dropout / clipping.
    if rng.random() < 0.10:
        start = int(rng.integers(0, WINDOW_SAMPLES - 400))
        buf[start:start + 400] = 0.0
    if rng.random() < 0.10:
        buf = np.clip(buf * rng.uniform(1.0, 2.0), -1.0, 1.0)

    return logmel_from_wav(buf, mel_filters, hann)


def build_dataset(clips: list[dict], mel_filters: np.ndarray, hann: np.ndarray, per_clip: int) -> tuple[np.ndarray, np.ndarray]:
    positives = [c for c in clips if c["label"] == 1]
    negatives = [c for c in clips if c["label"] == 0]
    print(f"Positives: {len(positives)}, negatives: {len(negatives)}")

    # Cache decoded audio so we do not repeatedly resample the same file.
    decoded: dict[str, np.ndarray] = {}
    for clip in clips:
        path = clip["path"]
        if path not in decoded:
            try:
                decoded[path] = load_wav(Path(path))
            except Exception as exc:
                print(f"  skip {path}: {exc}")
                decoded[path] = np.zeros(0, dtype=np.float32)
    decoded = {k: v for k, v in decoded.items() if len(v) > 0}
    pos_audio = [decoded[c["path"]] for c in positives if c["path"] in decoded]
    neg_audio = [decoded[c["path"]] for c in negatives if c["path"] in decoded]
    if not pos_audio or not neg_audio:
        raise SystemExit("Not enough usable audio")

    examples: list[np.ndarray] = []
    labels: list[int] = []
    for i in range(per_clip):
        for audio in pos_audio:
            examples.append(make_example(audio, True, mel_filters, hann, neg_audio))
            labels.append(1)
        for audio in neg_audio:
            examples.append(make_example(audio, False, mel_filters, hann, neg_audio))
            labels.append(0)
        if (i + 1) % 2 == 0:
            print(f"  augmented pass {i + 1}/{per_clip}: {len(examples)} examples")

    x = np.stack(examples).astype(np.float32)
    y = np.asarray(labels, dtype=np.float32)
    # Shuffle.
    order = np.random.default_rng(1234).permutation(len(x))
    return x[order], y[order]


# ---------------------------------------------------------------------------
# Model
# ---------------------------------------------------------------------------
class KwsNet(nn.Module):
    def __init__(self):
        super().__init__()
        self.conv1 = nn.Conv2d(1, 24, 3, padding=1, bias=False)
        self.bn1 = nn.BatchNorm2d(24)
        self.conv2 = nn.Conv2d(24, 32, 3, padding=1, bias=False)
        self.bn2 = nn.BatchNorm2d(32)
        self.conv3 = nn.Conv2d(32, 32, 3, padding=1, bias=False)
        self.bn3 = nn.BatchNorm2d(32)
        self.fc1 = nn.Linear(32, 64)
        self.fc2 = nn.Linear(64, 1)
        self.drop = nn.Dropout(0.20)

    def forward(self, x):
        x = F.relu(self.bn1(self.conv1(x)))
        x = F.max_pool2d(x, 2)
        x = F.relu(self.bn2(self.conv2(x)))
        x = F.max_pool2d(x, 2)
        x = F.relu(self.bn3(self.conv3(x)))
        x = F.max_pool2d(x, 2)
        x = x.mean(dim=(2, 3))
        x = self.drop(F.relu(self.fc1(x)))
        return self.fc2(x)


def fold_conv_bn(conv: nn.Conv2d, bn: nn.BatchNorm2d) -> tuple[np.ndarray, np.ndarray]:
    """Fold a Conv2d followed by BatchNorm2d into a single conv weight/bias."""
    w = conv.weight.detach().cpu().numpy().astype(np.float64)
    b = (
        conv.bias.detach().cpu().numpy().astype(np.float64)
        if conv.bias is not None
        else np.zeros(w.shape[0], dtype=np.float64)
    )
    gamma = bn.weight.detach().cpu().numpy().astype(np.float64)
    beta = bn.bias.detach().cpu().numpy().astype(np.float64)
    mean = bn.running_mean.detach().cpu().numpy().astype(np.float64)
    var = bn.running_var.detach().cpu().numpy().astype(np.float64)
    scale = gamma / np.sqrt(var + bn.eps)
    w_folded = w * scale[:, None, None, None]
    b_folded = (b - mean) * scale + beta
    return w_folded.astype(np.float32), b_folded.astype(np.float32)


def train_model(x: np.ndarray, y: np.ndarray, epochs: int, batch_size: int) -> KwsNet:
    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    print(f"Training on {device}")
    xt = torch.from_numpy(x).unsqueeze(1)  # [N, 1, 40, 80]
    yt = torch.from_numpy(y).unsqueeze(1)

    # Stratified split.
    rng = np.random.default_rng(7)
    pos_idx = np.flatnonzero(y == 1)
    neg_idx = np.flatnonzero(y == 0)
    rng.shuffle(pos_idx)
    rng.shuffle(neg_idx)
    val_pos = pos_idx[: max(1, len(pos_idx) // 5)]
    val_neg = neg_idx[: max(1, len(neg_idx) // 5)]
    val_idx = np.concatenate([val_pos, val_neg])
    train_idx = np.setdiff1d(np.arange(len(y)), val_idx)
    rng.shuffle(train_idx)
    rng.shuffle(val_idx)

    train_ds = torch.utils.data.TensorDataset(xt[train_idx], yt[train_idx])
    val_ds = torch.utils.data.TensorDataset(xt[val_idx], yt[val_idx])
    train_loader = torch.utils.data.DataLoader(train_ds, batch_size=batch_size, shuffle=True, drop_last=False)
    val_loader = torch.utils.data.DataLoader(val_ds, batch_size=batch_size, shuffle=False)

    model = KwsNet().to(device)
    optimizer = torch.optim.AdamW(model.parameters(), lr=2.0e-3, weight_decay=2e-4)
    scheduler = torch.optim.lr_scheduler.CosineAnnealingLR(optimizer, T_max=epochs)
    # Positives are the minority and are deliberately heavily augmented.
    # Weighting them keeps the model from collapsing to "not the keyword".
    criterion = nn.BCEWithLogitsLoss(pos_weight=torch.tensor([3.0], device=device))

    best_state = None
    best_val = 1e9
    for epoch in range(epochs):
        model.train()
        total = 0.0
        for xb, yb in train_loader:
            xb = xb.to(device)
            yb = yb.to(device)
            optimizer.zero_grad(set_to_none=True)
            logits = model(xb)
            loss = criterion(logits, yb)
            loss.backward()
            optimizer.step()
            total += float(loss.item()) * len(xb)
        scheduler.step()

        model.eval()
        val_loss = 0.0
        correct = 0
        total_n = 0
        with torch.no_grad():
            for xb, yb in val_loader:
                xb = xb.to(device)
                yb = yb.to(device)
                logits = model(xb)
                val_loss += float(criterion(logits, yb).item()) * len(xb)
                pred = (torch.sigmoid(logits) >= 0.5).float()
                correct += int((pred == yb).sum().item())
                total_n += len(xb)
        val_loss /= max(1, total_n)
        acc = correct / max(1, total_n)
        print(f"epoch {epoch + 1:02d}/{epochs}: train={total / max(1, len(train_idx)):.4f} val={val_loss:.4f} acc={acc:.3f}")
        if val_loss < best_val:
            best_val = val_loss
            best_state = {k: v.detach().cpu().clone() for k, v in model.state_dict().items()}

    if best_state is not None:
        model.load_state_dict(best_state)
    WORK_DIR.mkdir(parents=True, exist_ok=True)
    torch.save(model.state_dict(), WORK_DIR / "model.pt")
    return model


# ---------------------------------------------------------------------------
# C++ export
# ---------------------------------------------------------------------------
def fmt_float(value: float) -> str:
    # Compact but enough precision for float32.  C++ needs a decimal point
    # or an exponent before the 'f' suffix, so "0f" and "1f" are invalid.
    text = f"{value:.8g}"
    if ("." not in text) and ("e" not in text) and ("E" not in text):
        text += ".0"
    return text + "f"


def write_float_array(name: str, array: np.ndarray, out: list[str]) -> None:
    flat = np.asarray(array, dtype=np.float32).reshape(-1)
    out.append(f"const float {name}[{flat.size}] = {{")
    for i in range(0, flat.size, 10):
        chunk = ", ".join(fmt_float(float(v)) for v in flat[i:i + 10])
        out.append(f"    {chunk},")
    out.append("};")
    out.append("")


def export_model(model: KwsNet, mel_filters: np.ndarray, report: dict) -> None:
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    hpp = OUT_DIR / "miku_kws_model.hpp"
    cpp = OUT_DIR / "miku_kws_model.cpp"

    conv1_out = int(model.conv1.out_channels)
    conv2_out = int(model.conv2.out_channels)
    conv3_out = int(model.conv3.out_channels)
    fc1_out = int(model.fc1.out_features)
    hpp.write_text(
        f"""#pragma once
// Auto-generated by tools/train_miku_kws.py. Do not edit by hand.

namespace esp_brookesia::agent::miku_kws_model {{

inline constexpr int kSampleRate = 16000;
inline constexpr int kWin = 400;
inline constexpr int kHop = 160;
inline constexpr int kFft = 512;
inline constexpr int kMels = 40;
inline constexpr int kFrames = 80;
inline constexpr int kWindowSamples = 16000;

inline constexpr int kConv1In = 1;
inline constexpr int kConv1Out = {conv1_out};
inline constexpr int kConv2Out = {conv2_out};
inline constexpr int kConv3Out = {conv3_out};
inline constexpr int kFc1In = {conv3_out};
inline constexpr int kFc1Out = {fc1_out};

extern const float kMelFilters[];
extern const float kHannWindow[];
extern const float kConv1W[];
extern const float kConv1B[];
extern const float kConv2W[];
extern const float kConv2B[];
extern const float kConv3W[];
extern const float kConv3B[];
extern const float kFc1W[];
extern const float kFc1B[];
extern const float kFc2W[];
extern const float kFc2B[];

}} // namespace esp_brookesia::agent::miku_kws_model
""",
        encoding="utf-8",
    )

    hann = np.hanning(WIN).astype(np.float32)
    lines: list[str] = [
        "// Auto-generated by tools/train_miku_kws.py. Do not edit by hand.",
        '#include "miku_kws_model.hpp"',
        "",
        "namespace esp_brookesia::agent::miku_kws_model {",
        "",
    ]
    write_float_array("kMelFilters", mel_filters, lines)
    write_float_array("kHannWindow", hann, lines)

    sd = model.state_dict()
    w1, b1 = fold_conv_bn(model.conv1, model.bn1)
    w2, b2 = fold_conv_bn(model.conv2, model.bn2)
    w3, b3 = fold_conv_bn(model.conv3, model.bn3)
    write_float_array("kConv1W", w1, lines)
    write_float_array("kConv1B", b1, lines)
    write_float_array("kConv2W", w2, lines)
    write_float_array("kConv2B", b2, lines)
    write_float_array("kConv3W", w3, lines)
    write_float_array("kConv3B", b3, lines)
    write_float_array("kFc1W", sd["fc1.weight"].cpu().numpy(), lines)
    write_float_array("kFc1B", sd["fc1.bias"].cpu().numpy(), lines)
    write_float_array("kFc2W", sd["fc2.weight"].cpu().numpy(), lines)
    write_float_array("kFc2B", sd["fc2.bias"].cpu().numpy(), lines)
    lines.append("} // namespace esp_brookesia::agent::miku_kws_model")
    lines.append("")
    cpp.write_text("\n".join(lines), encoding="utf-8")

    report_path = WORK_DIR / "report.txt"
    report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"Wrote {cpp} ({cpp.stat().st_size} bytes)")
    print(f"Wrote {hpp}")
    print(f"Report: {report_path}")


def evaluate(model: KwsNet, x: np.ndarray, y: np.ndarray) -> dict:
    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    model.eval()
    with torch.no_grad():
        logits = model(torch.from_numpy(x).unsqueeze(1).to(device))
        probs = torch.sigmoid(logits).cpu().numpy().reshape(-1)
    pos = probs[y == 1]
    neg = probs[y == 0]
    thresholds = [0.5, 0.7, 0.8, 0.9]
    out = {}
    for t in thresholds:
        tpr = float(np.mean(pos >= t)) if len(pos) else 0.0
        fpr = float(np.mean(neg >= t)) if len(neg) else 0.0
        out[str(t)] = {"tpr": tpr, "fpr": fpr}
    out["pos_mean"] = float(np.mean(pos)) if len(pos) else 0.0
    out["neg_mean"] = float(np.mean(neg)) if len(neg) else 0.0
    out["pos_p05"] = float(np.percentile(pos, 5)) if len(pos) else 0.0
    out["neg_p95"] = float(np.percentile(neg, 95)) if len(neg) else 0.0
    return out


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--force-tts", action="store_true", help="regenerate all TTS clips")
    parser.add_argument("--per-clip", type=int, default=3, help="augmented passes per TTS clip")
    parser.add_argument("--epochs", type=int, default=28)
    parser.add_argument("--batch-size", type=int, default=128)
    parser.add_argument("--max-examples", type=int, default=18000)
    args = parser.parse_args()

    random.seed(20261128)
    np.random.seed(20261128)
    torch.manual_seed(20261128)

    WORK_DIR.mkdir(parents=True, exist_ok=True)
    clips = generate_tts(force=args.force_tts)
    mel_filters = build_mel_filters()
    hann = np.hanning(WIN).astype(np.float32)

    # Cache features if the same manifest/per-clip was used before.  This
    # makes repeated training runs much faster.
    cache_key = f"v5_{len(clips)}_{args.per_clip}_{args.max_examples}"
    cache_x = CACHE_DIR / f"x_{cache_key}.npy"
    cache_y = CACHE_DIR / f"y_{cache_key}.npy"
    if cache_x.exists() and cache_y.exists():
        print(f"Loading cached features {cache_x}")
        x = np.load(cache_x)
        y = np.load(cache_y)
    else:
        x, y = build_dataset(clips, mel_filters, hann, args.per_clip)
        if len(x) > args.max_examples:
            # Keep all positives and sample negatives.
            pos_idx = np.flatnonzero(y == 1)
            neg_idx = np.flatnonzero(y == 0)
            keep_neg = min(len(neg_idx), max(0, args.max_examples - len(pos_idx)))
            rng = np.random.default_rng(99)
            neg_idx = rng.choice(neg_idx, size=keep_neg, replace=False)
            idx = np.concatenate([pos_idx, neg_idx])
            rng.shuffle(idx)
            x = x[idx]
            y = y[idx]
        CACHE_DIR.mkdir(parents=True, exist_ok=True)
        np.save(cache_x, x)
        np.save(cache_y, y)
        print(f"Saved cached features {cache_x}")

    print(f"Dataset: x={x.shape}, positives={int(y.sum())}, negatives={int(len(y) - y.sum())}")
    model = train_model(x, y, args.epochs, args.batch_size)
    report = {
        "dataset": {"total": int(len(y)), "positives": int(y.sum()), "negatives": int(len(y) - y.sum())},
        "metrics": evaluate(model, x, y),
        "clips": len(clips),
        "per_clip": args.per_clip,
        "epochs": args.epochs,
    }
    print("Metrics:", json.dumps(report["metrics"], indent=2))
    export_model(model, mel_filters, report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
