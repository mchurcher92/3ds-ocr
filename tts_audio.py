"""On-demand Hybrid TTS service (Cloudflare D1/R2 human word audio -> Gemini TTS fallback)
with 16 kHz mono IMA-ADPCM BCWAV encoding for Nintendo 3DS CSND playback.
"""

from __future__ import annotations

import base64
import hashlib
import io
import json
import logging
import math
import os
import re
import struct
import subprocess
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import wave
from typing import Any, Callable, Dict, List, Optional, Tuple, Union

import numpy as np

logger = logging.getLogger("ocr_server.tts")

DEFAULT_TTS_SAMPLE_RATE = 24000
DEFAULT_TTS_MAX_BYTES = 256 * 1024  # 256 KiB (~21.8s at 24 kHz, ~32.7s at 16 kHz, ~43.6s at 12 kHz)
DEFAULT_TTS_GEMINI_VOICE = "Kore"
DEFAULT_TTS_GEMINI_MODELS: Tuple[str, ...] = (
    "gemini-3.8-flash-tts",
    "gemini-3.8-flash-lite-tts",
    "gemini-3.1-flash-tts-preview",
    "gemini-2.5-flash-preview-tts",
)
TTS_CACHE_VERSION = "v6"

# Standard IMA-ADPCM tables (verified against CTRPluginFramework_Hb/Sounds/snd/*.bcwav)
_IMA_STEP_TABLE: Tuple[int, ...] = (
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
)
_IMA_INDEX_TABLE: Tuple[int, ...] = (
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8,
)

# 3DS BCWAV container overhead: 0x40 (CWAV header) + 0x60 (INFO block) + 0x20 (DATA header) = 0xC0
BCWAV_HEADER_SIZE = 0x40
BCWAV_INFO_SIZE = 0x60
BCWAV_DATA_HEADER_SIZE = 0x20
BCWAV_PREFIX_SIZE = BCWAV_HEADER_SIZE + BCWAV_INFO_SIZE + BCWAV_DATA_HEADER_SIZE  # 192 bytes


def _sanitize_url_for_log(url: str) -> str:
    """Strip sensitive query params (apiKey, key, token) before logging."""
    try:
        parsed = urllib.parse.urlsplit(url)
        q = urllib.parse.parse_qsl(parsed.query, keep_blank_values=True)
        redacted = [
            (k, "***" if k.lower() in ("apikey", "api_key", "key", "token") else v)
            for k, v in q
        ]
        return urllib.parse.urlunsplit(
            (parsed.scheme, parsed.netloc, parsed.path, urllib.parse.urlencode(redacted), parsed.fragment)
        )
    except Exception:
        return "<url>"


def _pick_initial_step_index(samples: np.ndarray) -> int:
    """Choose a good initial IMA-ADPCM step index from the opening sample deltas."""
    if samples.size < 2:
        return 0
    window = samples[: min(9, samples.size)].astype(np.int32)
    delta = int(np.max(np.abs(np.diff(window))))
    if delta <= 0:
        return 0
    target = max(1, delta // 2)
    for idx, step in enumerate(_IMA_STEP_TABLE):
        if step >= target:
            return idx
    return 88


def encode_ima_adpcm(pcm16: np.ndarray, init_step_index: Optional[int] = None) -> Tuple[bytes, int, int]:
    """Encode mono int16 PCM samples to 4-bit IMA-ADPCM (low nibble first).

    Matches CTRPluginFramework_Hb/Sounds/snd/*.bcwav where context.data stores
    sample[0], context.tableIndex stores the initial step index, and nibble 0
    encodes sample[1].
    """
    arr = np.asarray(pcm16, dtype=np.int16).reshape(-1)
    if arr.size == 0:
        return b"", 0, 0

    init_sample = int(arr[0])
    if init_step_index is None:
        step_idx = _pick_initial_step_index(arr)
    else:
        step_idx = max(0, min(88, int(init_step_index)))
    init_idx_saved = step_idx

    # Samples to encode into nibbles start at index 1; pad total nibble count to a multiple of 8
    payload_samples = arr[1:]
    n_nibbles = int(payload_samples.size)
    padded_nibbles = max(8, ((n_nibbles + 7) // 8) * 8)

    pred = init_sample
    step_table = _IMA_STEP_TABLE
    idx_table = _IMA_INDEX_TABLE

    out = bytearray(padded_nibbles // 2)
    last_val = int(arr[-1])
    for i in range(padded_nibbles):
        sample = int(payload_samples[i]) if i < n_nibbles else last_val
        diff = sample - pred
        nibble = 0
        if diff < 0:
            nibble = 8
            diff = -diff

        step = step_table[step_idx]
        vpdiff = step >> 3
        if diff >= step:
            nibble |= 4
            diff -= step
            vpdiff += step
        step_half = step >> 1
        if diff >= step_half:
            nibble |= 2
            diff -= step_half
            vpdiff += step_half
        step_quarter = step >> 2
        if diff >= step_quarter:
            nibble |= 1
            vpdiff += step_quarter

        if nibble & 8:
            pred -= vpdiff
        else:
            pred += vpdiff
        if pred > 32767:
            pred = 32767
        elif pred < -32768:
            pred = -32768

        step_idx += idx_table[nibble]
        if step_idx < 0:
            step_idx = 0
        elif step_idx > 88:
            step_idx = 88

        byte_idx = i >> 1
        if (i & 1) == 0:
            out[byte_idx] = nibble & 0x0F
        else:
            out[byte_idx] |= (nibble & 0x0F) << 4

    return bytes(out), init_sample, init_idx_saved


def resample_pcm16(pcm16: np.ndarray, src_rate: int, dst_rate: int = DEFAULT_TTS_SAMPLE_RATE) -> np.ndarray:
    """Resample mono int16 PCM from src_rate to dst_rate."""
    arr = np.asarray(pcm16, dtype=np.int16).reshape(-1)
    if arr.size == 0 or src_rate <= 0 or dst_rate <= 0 or src_rate == dst_rate:
        return arr

    try:
        from scipy.signal import resample_poly

        g = math.gcd(int(dst_rate), int(src_rate))
        up = int(dst_rate) // g
        down = int(src_rate) // g
        y = resample_poly(arr.astype(np.float32), up, down)
        return np.clip(np.rint(y), -32768, 32767).astype(np.int16)
    except Exception:
        # Linear interpolation fallback
        dst_len = max(1, int(round(arr.size * (float(dst_rate) / float(src_rate)))))
        src_x = np.linspace(0.0, float(arr.size - 1), num=arr.size, dtype=np.float64)
        dst_x = np.linspace(0.0, float(arr.size - 1), num=dst_len, dtype=np.float64)
        y = np.interp(dst_x, src_x, arr.astype(np.float64))
        return np.clip(np.rint(y), -32768, 32767).astype(np.int16)


def normalize_pcm16_loudness(
    pcm16: np.ndarray,
    target_rms_db: float = -9.5,
    max_peak_db: float = -0.3,
    max_gain_db: float = 24.0,
) -> np.ndarray:
    """Normalize mono int16 speech loudness (active RMS) with a smooth soft-knee peak limiter."""
    arr = np.asarray(pcm16, dtype=np.int16).reshape(-1)
    if arr.size == 0:
        return arr

    x = arr.astype(np.float32) / 32768.0
    x = x - float(np.mean(x))
    peak = float(np.max(np.abs(x)))
    if peak < 1e-4:
        return arr

    # Use p99 for the speech gate so a single click/pop doesn't raise the threshold
    p99 = float(np.percentile(np.abs(x), 99))
    gate = max(0.005, p99 * 0.12)
    act_mask = np.abs(x) >= gate
    active = x[act_mask]
    if active.size > 0:
        rms = float(np.sqrt(np.mean(active * active)))
    else:
        rms = float(np.sqrt(np.mean(x * x)))

    target_rms = 10.0 ** (float(target_rms_db) / 20.0)
    max_peak = 10.0 ** (float(max_peak_db) / 20.0)
    max_gain = 10.0 ** (float(max_gain_db) / 20.0)

    def _soft_limit(sig: np.ndarray) -> np.ndarray:
        if float(np.max(np.abs(sig))) <= max_peak:
            return sig
        knee = 0.70 * max_peak
        headroom = max_peak - knee
        abs_s = np.abs(sig)
        mask = abs_s > knee
        if not np.any(mask):
            return sig
        mag = np.where(mask, knee + headroom * np.tanh((abs_s - knee) / headroom), abs_s)
        return np.sign(sig) * mag

    gain = min(target_rms / max(rms, 1e-6), max_gain)
    y = _soft_limit(x * gain)

    # One optional makeup pass if soft-limiting pulled active RMS below target
    if np.any(act_mask):
        rms2 = float(np.sqrt(np.mean(y[act_mask] * y[act_mask])))
        if rms2 < target_rms * 0.90:
            makeup = min(target_rms / max(rms2, 1e-6), 2.0)
            y = _soft_limit(y * makeup)

    return np.clip(np.rint(y * 32767.0), -32768, 32767).astype(np.int16)


def encode_pcm16_to_bcwav(
    pcm16: np.ndarray,
    src_rate: int,
    dst_rate: int = DEFAULT_TTS_SAMPLE_RATE,
    max_bytes: int = DEFAULT_TTS_MAX_BYTES,
    normalize: bool = True,
) -> bytes:
    """Resample mono int16 PCM and pack as a 3DS CSND-compatible IMA-ADPCM BCWAV container.

    Layout matches CTRPluginFramework_Hb/Sounds/snd/sound_cursor.bcwav:
      - 0x00..0x40: CWAV header (BOM=0xFEFF, version=0x02010000, 2 blocks)
      - 0x40..0xA0: INFO block (96 bytes, enc=3 IMA-ADPCM, mono, non-looped)
      - 0xA0..0xC0: DATA block header (32 bytes, payload starts at 0xC0)
      - 0xC0..end : 4-bit IMA-ADPCM data (padded to multiple of 8 samples / 4 bytes,
                    and optional trailing padding to 32-byte file alignment)
    """
    # Pick the highest sample rate where the entire clip fits within max_bytes.
    # Each byte of ADPCM holds 2 samples; reserve 32 bytes for alignment padding.
    max_adpcm_bytes = max(4, ((max_bytes - BCWAV_PREFIX_SIZE) // 32) * 32)
    max_samples = max_adpcm_bytes * 2  # +1 sample stored in context.data
    arr_in = np.asarray(pcm16, dtype=np.int16).reshape(-1)
    if arr_in.size == 0 or src_rate <= 0:
        raise ValueError("Cannot encode empty PCM buffer to BCWAV")

    duration_sec = float(arr_in.size) / float(src_rate)
    rate_candidates = [int(dst_rate)]
    for fallback_rate in (16000, 12000):
        if fallback_rate < int(dst_rate) and fallback_rate not in rate_candidates:
            rate_candidates.append(fallback_rate)

    eff_dst_rate = rate_candidates[-1]
    for cand_rate in rate_candidates:
        est_samples = int(math.ceil(duration_sec * float(cand_rate)))
        if est_samples <= max_samples + 1:
            eff_dst_rate = cand_rate
            break

    samples = resample_pcm16(arr_in, src_rate, eff_dst_rate)
    if samples.size == 0:
        raise ValueError("Cannot encode empty PCM buffer to BCWAV")

    if normalize:
        samples = normalize_pcm16_loudness(samples)

    # Only trim if the clip still exceeds max_bytes at the lowest fallback rate; fade out to avoid clicks.
    if samples.size > max_samples + 1:
        samples = samples[: max_samples + 1].copy()
        fade_len = min(samples.size, int(eff_dst_rate * 0.1))
        if fade_len > 1:
            fade = np.linspace(1.0, 0.0, num=fade_len, dtype=np.float32)
            samples[-fade_len:] = np.clip(
                np.rint(samples[-fade_len:].astype(np.float32) * fade), -32768, 32767
            ).astype(np.int16)

    adpcm_data, init_sample, init_step_index = encode_ima_adpcm(samples)
    sample_count = len(adpcm_data) * 2  # exact nibble count, multiple of 8

    # Pad DATA payload to 32-byte boundary for clean DMA/CSND alignment
    data_payload = adpcm_data
    rem = len(data_payload) % 32
    if rem:
        data_payload = data_payload + (b"\x00" * (32 - rem))

    data_block_size = BCWAV_DATA_HEADER_SIZE + len(data_payload)
    file_size = BCWAV_HEADER_SIZE + BCWAV_INFO_SIZE + data_block_size

    # CWAV header (0x40 bytes)
    header = bytearray(BCWAV_HEADER_SIZE)
    header[0:4] = b"CWAV"
    struct.pack_into("<HHI", header, 0x04, 0xFEFF, BCWAV_HEADER_SIZE, 0x02010000)
    struct.pack_into("<IH", header, 0x0C, file_size, 2)
    # Sized reference table: INFO (0x7000) and DATA (0x7001)
    struct.pack_into("<HHII", header, 0x14, 0x7000, 0, BCWAV_HEADER_SIZE, BCWAV_INFO_SIZE)
    struct.pack_into("<HHII", header, 0x20, 0x7001, 0, BCWAV_HEADER_SIZE + BCWAV_INFO_SIZE, data_block_size)

    # INFO block (0x60 bytes)
    info = bytearray(BCWAV_INFO_SIZE)
    info[0:4] = b"INFO"
    struct.pack_into("<I", info, 0x04, BCWAV_INFO_SIZE)
    struct.pack_into(
        "<BBHIIII",
        info,
        0x08,
        3,              # encoding: 3 = IMA-ADPCM (supported by 3DS CSND)
        0,              # is_looped: 0 = false
        0,              # padding
        int(eff_dst_rate),  # sample rate (Hz)
        0,              # loop start frame
        sample_count,   # loop end / total frames
        0,              # original loop start / padding
    )
    # Channel info reference table (count=1 at +0x1C)
    struct.pack_into("<I", info, 0x1C, 1)
    struct.pack_into("<HHI", info, 0x20, 0x7100, 0, 0x0C)  # ref relative to +0x1C -> +0x28
    # ChannelInfo struct at +0x28
    struct.pack_into("<HHI", info, 0x28, 0x1F00, 0, 0x18)  # sample data offset from DATA+8 (0xA8 + 0x18 = 0xC0)
    struct.pack_into("<HHI", info, 0x30, 0x0301, 0, 0x14)  # IMA-ADPCM info offset from +0x28 -> +0x3C
    struct.pack_into("<I", info, 0x38, 0)                  # reserved
    # IMA-ADPCM context (+0x3C) and loop context (+0x40): int16 data, uint8 tableIndex, uint8 pad
    struct.pack_into("<hBB", info, 0x3C, init_sample, init_step_index, 0)
    struct.pack_into("<hBB", info, 0x40, init_sample, init_step_index, 0)

    # DATA block header (0x20 bytes)
    data_hdr = bytearray(BCWAV_DATA_HEADER_SIZE)
    data_hdr[0:4] = b"DATA"
    struct.pack_into("<I", data_hdr, 0x04, data_block_size)

    return bytes(header) + bytes(info) + bytes(data_hdr) + data_payload


def _parse_pcm_rate_from_mime(mime_type: str, default_rate: int = 24000) -> int:
    if not mime_type:
        return default_rate
    m = re.search(r"rate\s*=\s*(\d+)", mime_type, flags=re.IGNORECASE)
    if m:
        try:
            r = int(m.group(1))
            if 4000 <= r <= 192000:
                return r
        except ValueError:
            pass
    return default_rate


def _decode_wav_bytes(audio_bytes: bytes) -> Tuple[np.ndarray, int]:
    with wave.open(io.BytesIO(audio_bytes), "rb") as w:
        n_channels = w.getnchannels()
        samp_width = w.getsampwidth()
        sample_rate = w.getframerate()
        raw = w.readframes(w.getnframes())
    if samp_width == 2:
        arr = np.frombuffer(raw, dtype="<i2")
    elif samp_width == 1:
        arr = ((np.frombuffer(raw, dtype=np.uint8).astype(np.int16) - 128) << 8).astype(np.int16)
    elif samp_width == 4:
        arr = (np.frombuffer(raw, dtype="<i4") >> 16).astype(np.int16)
    else:
        raise ValueError(f"Unsupported WAV sample width: {samp_width}")
    if n_channels > 1:
        arr = arr.reshape(-1, n_channels).mean(axis=1).astype(np.int16)
    return arr, int(sample_rate)


def _decode_with_ffmpeg(audio_bytes: bytes, target_rate: int) -> Tuple[np.ndarray, int]:
    tmp_path = ""
    try:
        with tempfile.NamedTemporaryFile(suffix=".audio", delete=False) as tf:
            tf.write(audio_bytes)
            tmp_path = tf.name
        proc = subprocess.run(
            [
                "ffmpeg",
                "-v", "error",
                "-i", tmp_path,
                "-f", "s16le",
                "-acodec", "pcm_s16le",
                "-ac", "1",
                "-ar", str(int(target_rate)),
                "-",
            ],
            capture_output=True,
            timeout=15,
            check=True,
        )
        return np.frombuffer(proc.stdout, dtype="<i2").copy(), int(target_rate)
    finally:
        if tmp_path:
            try:
                os.remove(tmp_path)
            except OSError:
                pass


def decode_audio_bytes_to_pcm16(
    audio_bytes: bytes,
    mime_type: str = "",
    target_rate: int = DEFAULT_TTS_SAMPLE_RATE,
) -> Tuple[np.ndarray, int]:
    """Decode raw Gemini PCM, WAV, or compressed audio (MP3/OGG/FLAC) to mono int16 PCM."""
    if not audio_bytes:
        raise ValueError("Empty audio bytes")

    mime_lower = (mime_type or "").lower()

    # 1. Raw PCM from Gemini (e.g. "audio/L16;codec=pcm;rate=24000")
    if "audio/l16" in mime_lower or "audio/pcm" in mime_lower or "codec=pcm" in mime_lower:
        rate = _parse_pcm_rate_from_mime(mime_type, default_rate=24000)
        usable_len = (len(audio_bytes) // 2) * 2
        if usable_len == 0:
            raise ValueError("PCM audio payload too short")
        arr = np.frombuffer(audio_bytes[:usable_len], dtype="<i2").copy()
        return arr, rate

    # 2. RIFF WAV container
    if audio_bytes[:4] == b"RIFF" and audio_bytes[8:12] == b"WAVE":
        return _decode_wav_bytes(audio_bytes)

    # 3. Compressed audio (MP3/OGG/FLAC) via miniaudio
    try:
        import miniaudio

        decoded = miniaudio.decode(
            audio_bytes,
            output_format=miniaudio.SampleFormat.SIGNED16,
            nchannels=1,
            sample_rate=int(target_rate),
        )
        arr = np.frombuffer(decoded.samples, dtype=np.int16).copy()
        return arr, int(decoded.sample_rate)
    except ImportError:
        logger.debug("miniaudio not installed; falling back to ffmpeg for audio decoding.")
    except Exception as exc:
        logger.warning("miniaudio decode failed (%s); trying ffmpeg fallback.", exc)

    # 4. Fallback to ffmpeg if available
    return _decode_with_ffmpeg(audio_bytes, target_rate)


def normalize_cf_list_url(raw_url: str) -> str:
    """Normalize a Cloudflare worker URL to its /audio/list endpoint."""
    u = (raw_url or "").strip()
    if not u:
        return ""
    parsed = urllib.parse.urlsplit(u)
    if not parsed.scheme or not parsed.netloc:
        return ""
    path = parsed.path.rstrip("/")
    for suffix in ("/audio/list", "/audio/direct", "/audio/play"):
        if path.endswith(suffix):
            path = path[: -len(suffix)] + "/audio/list"
            break
    else:
        path = (path + "/audio/list") if path else "/audio/list"
    return urllib.parse.urlunsplit((parsed.scheme, parsed.netloc, path, "", ""))


def _is_forbidden_translate_tts_url(url: str) -> bool:
    u = (url or "").lower()
    return "translate.google.com/translate_tts" in u or "translate_tts?" in u


class HybridTTSService:
    """On-demand Hybrid TTS service:
      - Word mode: Cloudflare D1/R2 /audio/list (human recordings) -> Gemini TTS fallback.
      - Sentence mode: Gemini TTS directly.
    Results are transcoded to 16 kHz mono IMA-ADPCM BCWAV (<= 128 KB) and cached on disk.
    """

    def __init__(
        self,
        cache_dir: str,
        config_loader: Callable[[], Dict[str, Any]],
        gemini_keys_loader: Callable[[], List[str]],
        post_gemini_json: Optional[Callable[[str, bytes, str, float], Dict[str, Any]]] = None,
        sample_rate: int = DEFAULT_TTS_SAMPLE_RATE,
        max_bytes: int = DEFAULT_TTS_MAX_BYTES,
        http_timeout_sec: float = 12.0,
        gemini_timeout_sec: float = 20.0,
        max_cache_files: int = 2000,
    ) -> None:
        self.cache_dir = cache_dir
        self._config_loader = config_loader
        self._gemini_keys_loader = gemini_keys_loader
        self._post_gemini_json = post_gemini_json
        self.sample_rate = int(sample_rate)
        self.max_bytes = int(max_bytes)
        self.http_timeout_sec = float(http_timeout_sec)
        self.gemini_timeout_sec = float(gemini_timeout_sec)
        self.max_cache_files = int(max_cache_files)
        self._cooldown_until: Dict[Tuple[int, str], float] = {}
        self._lock = threading.Lock()
        try:
            os.makedirs(self.cache_dir, exist_ok=True)
        except OSError:
            pass

    def _cache_path(self, mode: str, term: str, reading: str, voice: str, sample_rate: Optional[int] = None) -> str:
        sr = int(sample_rate) if sample_rate is not None else self.sample_rate
        raw = f"{mode}|{term}|{reading}|{voice}|{sr}|{TTS_CACHE_VERSION}"
        digest = hashlib.sha256(raw.encode("utf-8")).hexdigest()
        return os.path.join(self.cache_dir, f"{digest}.bcwav")

    def _read_cache(self, path: str) -> Optional[bytes]:
        try:
            if os.path.isfile(path):
                with open(path, "rb") as f:
                    data = f.read()
                if 64 <= len(data) <= self.max_bytes and data[:4] == b"CWAV":
                    try:
                        os.utime(path, None)
                    except OSError:
                        pass
                    return data
        except OSError:
            pass
        return None

    def _write_cache(self, path: str, data: bytes) -> None:
        if not data or len(data) > self.max_bytes:
            return
        try:
            os.makedirs(self.cache_dir, exist_ok=True)
            tmp = f"{path}.{os.getpid()}.{threading.get_ident()}.tmp"
            with open(tmp, "wb") as f:
                f.write(data)
            os.replace(tmp, path)
            self._prune_cache_if_needed()
        except OSError as exc:
            logger.debug("TTS cache write failed: %s", exc)

    def _prune_cache_if_needed(self) -> None:
        if self.max_cache_files <= 0:
            return
        try:
            entries = [
                os.path.join(self.cache_dir, name)
                for name in os.listdir(self.cache_dir)
                if name.endswith(".bcwav")
            ]
            if len(entries) <= self.max_cache_files:
                return
            entries.sort(key=lambda p: os.path.getmtime(p))
            for old in entries[: len(entries) - self.max_cache_files]:
                try:
                    os.remove(old)
                except OSError:
                    pass
        except OSError:
            pass

    def _fetch_http_bytes(self, url: str, timeout_sec: float) -> Optional[bytes]:
        req = urllib.request.Request(
            url,
            headers={
                "User-Agent": "3ds-ocr-server/1.0",
                "Accept": "*/*",
            },
            method="GET",
        )
        try:
            with urllib.request.urlopen(req, timeout=timeout_sec) as resp:
                if getattr(resp, "status", 200) == 200:
                    return resp.read()
        except Exception as exc:
            logger.warning("TTS HTTP GET failed for %s: %s", _sanitize_url_for_log(url), exc)
        return None

    def _try_cloudflare_word_audio(
        self,
        term: str,
        reading: str,
        cf_url: str,
        cf_api_key: str,
        cf_sources: str = "all",
        target_rate: Optional[int] = None,
    ) -> Optional[bytes]:
        """Query Cloudflare worker /audio/list (D1/R2 human recordings only) and fetch first match."""
        list_url = normalize_cf_list_url(cf_url)
        if not list_url:
            return None

        params: Dict[str, str] = {
            "term": term,
            "sources": cf_sources or "all",
        }
        if reading:
            params["reading"] = reading
        if cf_api_key:
            params["apiKey"] = cf_api_key

        full_list_url = f"{list_url}?{urllib.parse.urlencode(params)}"
        raw_json = self._fetch_http_bytes(full_list_url, self.http_timeout_sec)
        if not raw_json:
            return None

        try:
            payload = json.loads(raw_json.decode("utf-8"))
        except Exception as exc:
            logger.warning("Cloudflare /audio/list returned invalid JSON: %s", exc)
            return None

        if not isinstance(payload, dict) or payload.get("type") != "audioSourceList":
            return None

        audio_sources = payload.get("audioSources")
        if not isinstance(audio_sources, list) or not audio_sources:
            return None

        for src in audio_sources:
            if not isinstance(src, dict):
                continue
            item_url = str(src.get("url") or "").strip()
            if not item_url or not item_url.startswith(("https://", "http://")):
                continue
            if _is_forbidden_translate_tts_url(item_url):
                continue

            # Ensure apiKey is attached if configured and not already in URL
            if cf_api_key and "apiKey=" not in item_url and "apikey=" not in item_url.lower():
                sep = "&" if "?" in item_url else "?"
                item_url = f"{item_url}{sep}{urllib.parse.urlencode({'apiKey': cf_api_key})}"

            audio_bytes = self._fetch_http_bytes(item_url, self.http_timeout_sec)
            if not audio_bytes:
                continue
            try:
                eff_rate = int(target_rate) if target_rate is not None else self.sample_rate
                pcm, sr = decode_audio_bytes_to_pcm16(audio_bytes, target_rate=eff_rate)
                return encode_pcm16_to_bcwav(pcm, sr, dst_rate=eff_rate, max_bytes=self.max_bytes)
            except Exception as exc:
                logger.warning("Failed to transcode Cloudflare audio %s: %s", _sanitize_url_for_log(item_url), exc)
                continue

        return None

    def _default_post_gemini_json(self, path: str, payload: bytes, api_key: str, timeout_sec: float) -> Dict[str, Any]:
        url = f"https://generativelanguage.googleapis.com{path}?key={urllib.parse.quote(api_key, safe='')}"
        req = urllib.request.Request(
            url,
            data=payload,
            headers={"Content-Type": "application/json"},
            method="POST",
        )
        with urllib.request.urlopen(req, timeout=timeout_sec) as resp:
            return json.loads(resp.read().decode("utf-8"))

    def _get_gemini_tts_models(self, cfg: Dict[str, Any]) -> List[str]:
        configured = str(cfg.get("tts_gemini_model") or "").strip()
        models: List[str] = []
        if configured:
            models.append(configured)
        for m in DEFAULT_TTS_GEMINI_MODELS:
            if m not in models:
                models.append(m)
        return models

    def _try_gemini_tts(
        self,
        text: str,
        cfg: Dict[str, Any],
        voice: str,
        target_rate: Optional[int] = None,
    ) -> Tuple[Optional[bytes], str]:
        api_keys = [k for k in (self._gemini_keys_loader() or []) if k]
        if not api_keys:
            return None, "TTS unavailable (no API key)"

        models = self._get_gemini_tts_models(cfg)
        pairs = [(ki, k, m) for m in models for ki, k in enumerate(api_keys)]
        now = time.monotonic()
        with self._lock:
            active = [(ki, k, m) for (ki, k, m) in pairs if self._cooldown_until.get((ki, m), 0.0) <= now]
        ordered = active if active else pairs

        poster = self._post_gemini_json or self._default_post_gemini_json
        body_dict = {
            "contents": [{"parts": [{"text": text}]}],
            "generationConfig": {
                "responseModalities": ["AUDIO"],
                "speechConfig": {
                    "languageCode": "ja-JP",
                    "voiceConfig": {
                        "prebuiltVoiceConfig": {
                            "voiceName": voice,
                        }
                    },
                },
            },
        }
        payload_bytes = json.dumps(body_dict).encode("utf-8")

        last_err = "Gemini TTS failed"
        for key_idx, key_val, model_name in ordered:
            path = f"/v1beta/models/{urllib.parse.quote(model_name)}:generateContent"
            try:
                resp_obj = poster(path, payload_bytes, key_val, self.gemini_timeout_sec)
                cands = resp_obj.get("candidates") or []
                if not cands:
                    last_err = f"Gemini TTS empty response ({model_name})"
                    continue
                parts = (cands[0].get("content") or {}).get("parts") or []
                audio_b64 = ""
                mime_type = ""
                for part in parts:
                    if not isinstance(part, dict):
                        continue
                    inline = part.get("inlineData") or part.get("inline_data")
                    if isinstance(inline, dict) and inline.get("data"):
                        audio_b64 = str(inline["data"])
                        mime_type = str(inline.get("mimeType") or inline.get("mime_type") or "")
                        break
                if not audio_b64:
                    last_err = f"Gemini TTS returned no audio ({model_name})"
                    continue

                raw_audio = base64.b64decode(audio_b64)
                eff_rate = int(target_rate) if target_rate is not None else self.sample_rate
                pcm, sr = decode_audio_bytes_to_pcm16(raw_audio, mime_type=mime_type, target_rate=eff_rate)
                bcwav = encode_pcm16_to_bcwav(pcm, sr, dst_rate=eff_rate, max_bytes=self.max_bytes)
                with self._lock:
                    self._cooldown_until.pop((key_idx, model_name), None)
                return bcwav, "Gemini TTS"
            except Exception as exc:
                http_code = getattr(exc, "code", None)
                if http_code in (401, 403, 429):
                    cooldown_sec = 300.0
                elif http_code == 404:
                    cooldown_sec = 600.0
                elif http_code == 503:
                    cooldown_sec = 15.0
                else:
                    cooldown_sec = 60.0
                with self._lock:
                    self._cooldown_until[(key_idx, model_name)] = time.monotonic() + cooldown_sec
                last_err = f"TTS failed ({http_code or type(exc).__name__})"
                logger.warning(
                    "Gemini TTS failed key#%d model=%s (%s); cooling down %.0fs.",
                    key_idx + 1,
                    model_name,
                    exc,
                    cooldown_sec,
                )

        return None, last_err

    def synthesize_bcwav(
        self,
        term: str,
        reading: str = "",
        mode: str = "word",
    ) -> Tuple[Optional[bytes], str]:
        """Return (bcwav_bytes, source_label) or (None, error_reason)."""
        cfg = self._config_loader() or {}
        if not bool(cfg.get("tts_enabled", True)):
            return None, "TTS disabled in launcher"

        clean_term = (term or "").strip()
        clean_reading = (reading or "").strip()
        clean_mode = "sentence" if mode == "sentence" else "word"

        if clean_mode == "sentence":
            speak_text = clean_term
        else:
            speak_text = clean_term or clean_reading

        if not speak_text:
            return None, "No text to speak"

        voice = str(cfg.get("tts_gemini_voice") or DEFAULT_TTS_GEMINI_VOICE).strip() or DEFAULT_TTS_GEMINI_VOICE
        try:
            eff_rate = int(cfg.get("tts_sample_rate", self.sample_rate))
        except (TypeError, ValueError):
            eff_rate = self.sample_rate
        eff_rate = max(8000, min(32000, eff_rate))
        cache_path = self._cache_path(clean_mode, clean_term, clean_reading, voice, sample_rate=eff_rate)
        cached = self._read_cache(cache_path)
        if cached is not None:
            return cached, "Cache"

        # Word mode: try Cloudflare D1/R2 human recordings first (/audio/list only, never /audio/direct or translate_tts)
        if clean_mode == "word":
            cf_url = str(cfg.get("tts_cf_url") or "").strip()
            cf_api_key = str(cfg.get("tts_cf_api_key") or os.environ.get("TTS_CF_API_KEY", "")).strip()
            cf_sources = str(cfg.get("tts_cf_sources") or "all").strip() or "all"
            if cf_url:
                cf_bcwav = self._try_cloudflare_word_audio(
                    clean_term or clean_reading,
                    clean_reading,
                    cf_url,
                    cf_api_key,
                    cf_sources,
                    target_rate=eff_rate,
                )
                if cf_bcwav is not None:
                    self._write_cache(cache_path, cf_bcwav)
                    return cf_bcwav, "Cloudflare DB"

        # Fallback (or sentence mode): Gemini TTS
        gem_bcwav, gem_label = self._try_gemini_tts(speak_text, cfg, voice, target_rate=eff_rate)
        if gem_bcwav is not None:
            self._write_cache(cache_path, gem_bcwav)
            return gem_bcwav, gem_label

        return None, gem_label
