#!/usr/bin/env python3
"""
Aegisub-Hibiki TransNetV2 GPU/CPU Keyframe Detector (v2 Streaming NVDEC Pipeline).

Self-contained PyTorch runner based on official soCzech/TransNetV2 (MIT License).
High-speed producer-consumer architecture:
  - Producer thread: FFmpeg CUDA NVDEC hardware decode + GPU `scale_cuda=48:27`
    (with automatic fallback to CUDA+CPU scale -> multi-threaded CPU skip_loop_filter -> PyAV/OpenCV),
    streaming raw 48x27 RGB24 frames in 50-frame stride chunks into 100-frame sliding windows.
  - Consumer thread: Batched GPU inference (batch_windows=64, bf16/fp16 autocast, pinned memory)
    overlapped with decoding, keeping RAM constant (<200 MB) and reaching 600-1500+ FPS on RTX GPUs.
"""

from __future__ import annotations

import argparse
import os
import queue
import shutil
import signal
import subprocess
import sys
import threading
import time
import urllib.request
from pathlib import Path

import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F


SCRIPT_VERSION = "2.0"
WEIGHTS_FILENAME = "transnetv2-pytorch-weights.pth"
WEIGHTS_URLS = [
    "https://huggingface.co/MiaoshouAI/transnetv2-pytorch-weights/resolve/main/transnetv2-pytorch-weights.pth",
    "https://hf-mirror.com/MiaoshouAI/transnetv2-pytorch-weights/resolve/main/transnetv2-pytorch-weights.pth",
]

FRAME_W = 48
FRAME_H = 27
FRAME_BYTES = FRAME_W * FRAME_H * 3  # 3888 bytes per 48x27 RGB24 frame
STRIDE_FRAMES = 50
WINDOW_FRAMES = 100

_active_procs: list[subprocess.Popen] = []
_active_procs_lock = threading.Lock()


def _kill_active_procs() -> None:
    with _active_procs_lock:
        for p in _active_procs:
            try:
                if p.poll() is None:
                    p.kill()
            except Exception:
                pass
        _active_procs.clear()


def _signal_handler(_signum, _frame) -> None:
    _kill_active_procs()
    os._exit(1)


for _sig in (signal.SIGINT, signal.SIGTERM):
    try:
        signal.signal(_sig, _signal_handler)
    except Exception:
        pass


class Conv3DConfigurable(nn.Module):
    def __init__(self, in_filters: int, filters: int, dilation_rate: int, use_bias: bool = True):
        super().__init__()
        conv1 = nn.Conv3d(
            in_filters, 2 * filters, kernel_size=(1, 3, 3),
            dilation=(1, 1, 1), padding=(0, 1, 1), bias=False,
        )
        conv2 = nn.Conv3d(
            2 * filters, filters, kernel_size=(3, 1, 1),
            dilation=(dilation_rate, 1, 1), padding=(dilation_rate, 0, 0), bias=use_bias,
        )
        self.layers = nn.ModuleList([conv1, conv2])

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        for layer in self.layers:
            x = layer(x)
        return x


class DilatedDCNNV2(nn.Module):
    def __init__(self, in_filters: int, filters: int, batch_norm: bool = True, activation=None):
        super().__init__()
        self.Conv3D_1 = Conv3DConfigurable(in_filters, filters, 1, use_bias=not batch_norm)
        self.Conv3D_2 = Conv3DConfigurable(in_filters, filters, 2, use_bias=not batch_norm)
        self.Conv3D_4 = Conv3DConfigurable(in_filters, filters, 4, use_bias=not batch_norm)
        self.Conv3D_8 = Conv3DConfigurable(in_filters, filters, 8, use_bias=not batch_norm)
        self.bn = nn.BatchNorm3d(filters * 4, eps=1e-3) if batch_norm else None
        self.activation = activation

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        x = torch.cat([self.Conv3D_1(x), self.Conv3D_2(x), self.Conv3D_4(x), self.Conv3D_8(x)], dim=1)
        if self.bn is not None:
            x = self.bn(x)
        if self.activation is not None:
            x = self.activation(x)
        return x


class StackedDDCNNV2(nn.Module):
    def __init__(self, in_filters: int, n_blocks: int, filters: int):
        super().__init__()
        self.DDCNN = nn.ModuleList([
            DilatedDCNNV2(
                in_filters if i == 1 else filters * 4,
                filters,
                activation=F.relu if i != n_blocks else None,
            )
            for i in range(1, n_blocks + 1)
        ])
        self.pool = nn.AvgPool3d(kernel_size=(1, 2, 2))

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        shortcut = None
        for block in self.DDCNN:
            x = block(x)
            if shortcut is None:
                shortcut = x
        x = F.relu(x)
        x = x + shortcut
        return self.pool(x)


class FrameSimilarity(nn.Module):
    def __init__(self, in_filters: int, similarity_dim: int = 128, lookup_window: int = 101, output_dim: int = 128):
        super().__init__()
        self.projection = nn.Linear(in_filters, similarity_dim, bias=True)
        self.fc = nn.Linear(lookup_window, output_dim)
        self.lookup_window = lookup_window

    def forward(self, inputs: list[torch.Tensor]) -> torch.Tensor:
        x = torch.cat([torch.mean(t, dim=[3, 4]) for t in inputs], dim=1).transpose(1, 2)
        x = F.normalize(self.projection(x), p=2, dim=2)
        b, t = x.shape[0], x.shape[1]
        sim = torch.bmm(x, x.transpose(1, 2))
        pad = (self.lookup_window - 1) // 2
        sim_pad = F.pad(sim, [pad, pad])
        b_idx = torch.arange(b, device=x.device).view(b, 1, 1).expand(b, t, self.lookup_window)
        t_idx = torch.arange(t, device=x.device).view(1, t, 1).expand(b, t, self.lookup_window)
        l_idx = torch.arange(self.lookup_window, device=x.device).view(1, 1, self.lookup_window) + t_idx
        return F.relu(self.fc(sim_pad[b_idx, t_idx, l_idx]))


class ColorHistograms(nn.Module):
    def __init__(self, lookup_window: int = 101, output_dim: int = 128):
        super().__init__()
        self.fc = nn.Linear(lookup_window, output_dim)
        self.lookup_window = lookup_window

    @staticmethod
    def compute_color_histograms(frames: torch.Tensor) -> torch.Tensor:
        f = frames.int()
        b, t, h, w, _ = f.shape
        flat = f.view(b * t, h * w, 3)
        binned = ((flat[:, :, 0] >> 5) << 6) + ((flat[:, :, 1] >> 5) << 3) + (flat[:, :, 2] >> 5)
        prefix = (torch.arange(b * t, device=frames.device) << 9).view(-1, 1)
        idx = (binned + prefix).view(-1)
        hist = torch.zeros(b * t * 512, dtype=torch.int32, device=frames.device)
        hist.scatter_add_(0, idx, torch.ones(idx.numel(), dtype=torch.int32, device=frames.device))
        return F.normalize(hist.view(b, t, 512).float(), p=2, dim=2)

    def forward(self, inputs: torch.Tensor) -> torch.Tensor:
        x = self.compute_color_histograms(inputs)
        b, t = x.shape[0], x.shape[1]
        sim = torch.bmm(x, x.transpose(1, 2))
        pad = (self.lookup_window - 1) // 2
        sim_pad = F.pad(sim, [pad, pad])
        b_idx = torch.arange(b, device=x.device).view(b, 1, 1).expand(b, t, self.lookup_window)
        t_idx = torch.arange(t, device=x.device).view(1, t, 1).expand(b, t, self.lookup_window)
        l_idx = torch.arange(self.lookup_window, device=x.device).view(1, 1, self.lookup_window) + t_idx
        return F.relu(self.fc(sim_pad[b_idx, t_idx, l_idx]))


class TransNetV2(nn.Module):
    def __init__(self, F_dim: int = 16, L: int = 3, S: int = 2, D: int = 1024):
        super().__init__()
        self.SDDCNN = nn.ModuleList(
            [StackedDDCNNV2(in_filters=3, n_blocks=S, filters=F_dim)] +
            [StackedDDCNNV2(in_filters=(F_dim * 2 ** (i - 1)) * 4, n_blocks=S, filters=F_dim * 2 ** i) for i in range(1, L)]
        )
        self.frame_sim_layer = FrameSimilarity(sum((F_dim * 2 ** i) * 4 for i in range(L)))
        self.color_hist_layer = ColorHistograms()
        self.dropout = nn.Dropout(0.5)
        out_dim = ((F_dim * 2 ** (L - 1)) * 4) * 3 * 6 + 128 + 128
        self.fc1 = nn.Linear(out_dim, D)
        self.cls_layer1 = nn.Linear(D, 1)
        self.cls_layer2 = nn.Linear(D, 1)
        self.eval()

    def forward(self, inputs: torch.Tensor):
        x = inputs.permute(0, 4, 1, 2, 3).float().div_(255.0)
        block_features = []
        for block in self.SDDCNN:
            x = block(x)
            block_features.append(x)
        x = x.permute(0, 2, 3, 4, 1)
        x = x.reshape(x.shape[0], x.shape[1], -1)
        x = torch.cat([self.frame_sim_layer(block_features), x], dim=2)
        x = torch.cat([self.color_hist_layer(inputs), x], dim=2)
        x = F.relu(self.fc1(x))
        one_hot = self.cls_layer1(x)
        return one_hot, {"many_hot": self.cls_layer2(x)}


def ensure_weights(weights_arg: str | None, cache_dir: str | None) -> Path:
    if weights_arg:
        p = Path(weights_arg)
        if p.is_file():
            return p
        raise FileNotFoundError(f"TransNetV2 weights not found: {p}")

    base = Path(cache_dir) if cache_dir else Path(os.environ.get("LOCALAPPDATA", Path.home())) / "Aegisub-Hibiki" / "models"
    base.mkdir(parents=True, exist_ok=True)
    target = base / WEIGHTS_FILENAME
    if target.is_file() and target.stat().st_size > 1_000_000:
        return target

    print("STAGE downloading_weights", flush=True)
    tmp = target.with_suffix(".pth.part")
    last_err: Exception | None = None
    for url in WEIGHTS_URLS:
        try:
            req = urllib.request.Request(url, headers={"User-Agent": "Aegisub-Hibiki/270101"})
            with urllib.request.urlopen(req, timeout=60) as resp, open(tmp, "wb") as out:
                total = int(resp.headers.get("Content-Length", "0") or "0")
                done = 0
                while True:
                    chunk = resp.read(262144)
                    if not chunk:
                        break
                    out.write(chunk)
                    done += len(chunk)
                    if total > 0:
                        print(f"PROGRESS {done // 1024} {total // 1024}", flush=True)
            if tmp.stat().st_size > 1_000_000:
                tmp.replace(target)
                return target
        except Exception as exc:
            last_err = exc
            if tmp.exists():
                tmp.unlink(missing_ok=True)
    raise RuntimeError(f"Failed to download TransNetV2 weights: {last_err}")


def _win_no_window_flags() -> int:
    return getattr(subprocess, "CREATE_NO_WINDOW", 0) if os.name == "nt" else 0


def probe_video_meta(video_path: str) -> tuple[float, int]:
    """Quickly probe FPS and estimated total frame count via ffprobe (or PyAV fallback)."""
    fps = 24000.0 / 1001.0
    est_frames = 0

    ffprobe = shutil.which("ffprobe")
    if ffprobe:
        try:
            cmd = [
                ffprobe, "-v", "error", "-select_streams", "v:0",
                "-show_entries", "stream=avg_frame_rate,r_frame_rate,nb_frames,duration:format=duration",
                "-of", "default=noprint_wrappers=1", video_path,
            ]
            out = subprocess.check_output(
                cmd, stderr=subprocess.DEVNULL, timeout=8,
                creationflags=_win_no_window_flags(),
            ).decode("utf-8", errors="ignore")
            kv: dict[str, str] = {}
            for line in out.splitlines():
                if "=" in line:
                    k, v = line.split("=", 1)
                    k, v = k.strip(), v.strip()
                    if v and v != "N/A" and k not in kv:
                        kv[k] = v
            for rk in ("avg_frame_rate", "r_frame_rate"):
                if rk in kv and "/" in kv[rk]:
                    num, den = kv[rk].split("/", 1)
                    if float(den) > 0 and float(num) > 0:
                        cand = float(num) / float(den)
                        if 1.0 <= cand <= 240.0:
                            fps = cand
                            break
            if "nb_frames" in kv and kv["nb_frames"].isdigit():
                est_frames = int(kv["nb_frames"])
            if est_frames <= 0 and "duration" in kv:
                est_frames = int(float(kv["duration"]) * fps)
        except Exception:
            pass

    if est_frames <= 0:
        try:
            import av  # type: ignore

            with av.open(video_path) as c:
                st = c.streams.video[0]
                if st.average_rate:
                    fps = float(st.average_rate)
                est_frames = st.frames or (int((c.duration / 1_000_000.0) * fps) if c.duration else 0)
        except Exception:
            pass

    return fps, max(1, est_frames)


def _read_exact(stream, nbytes: int) -> bytes:
    """Read up to nbytes from a blocking pipe until EOF or exact fill."""
    chunks: list[bytes] = []
    remaining = nbytes
    while remaining > 0:
        b = stream.read(remaining)
        if not b:
            break
        chunks.append(b)
        remaining -= len(b)
    if not chunks:
        return b""
    return chunks[0] if len(chunks) == 1 else b"".join(chunks)


def _open_ffmpeg_stream(video_path: str, use_cuda: bool) -> tuple[subprocess.Popen | None, str, bytes]:
    """
    Launch the fastest working FFmpeg decode+scale pipe and validate by reading the first frame.
    Returns (process, backend_label, first_chunk_bytes).
    """
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        return None, "", b""

    candidates: list[tuple[str, list[str]]] = []
    if use_cuda:
        # Tier 1: Full NVDEC + CUDA GPU resize to 48x27 -> minimal PCIe transfer
        candidates.append((
            "NVDEC+CUDA",
            [
                ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin",
                "-hwaccel", "cuda", "-hwaccel_output_format", "cuda",
                "-i", video_path,
                "-map", "0:v:0", "-an", "-sn", "-dn", "-vsync", "0",
                "-vf", f"scale_cuda={FRAME_W}:{FRAME_H}:format=nv12,hwdownload,format=nv12,format=rgb24",
                "-f", "rawvideo", "-pix_fmt", "rgb24", "-",
            ],
        ))
        # Tier 2: NVDEC hardware decode + fast CPU bilinear scale
        candidates.append((
            "NVDEC",
            [
                ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin",
                "-hwaccel", "cuda",
                "-i", video_path,
                "-map", "0:v:0", "-an", "-sn", "-dn", "-vsync", "0",
                "-vf", f"scale={FRAME_W}:{FRAME_H}:flags=fast_bilinear",
                "-f", "rawvideo", "-pix_fmt", "rgb24", "-",
            ],
        ))
    # Tier 3: Fast multi-threaded CPU decode skipping deblocking loop filter
    candidates.append((
        "FFmpeg-CPU",
        [
            ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin",
            "-threads", "0", "-skip_loop_filter", "all",
            "-i", video_path,
            "-map", "0:v:0", "-an", "-sn", "-dn", "-vsync", "0",
            "-vf", f"scale={FRAME_W}:{FRAME_H}:flags=fast_bilinear",
            "-f", "rawvideo", "-pix_fmt", "rgb24", "-",
        ],
    ))

    probe_bytes = STRIDE_FRAMES * FRAME_BYTES  # Try grabbing first 50 frames immediately
    for label, cmd in candidates:
        proc = None
        try:
            proc = subprocess.Popen(
                cmd,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                bufsize=max(probe_bytes * 4, 1 << 20),
                creationflags=_win_no_window_flags(),
            )
            with _active_procs_lock:
                _active_procs.append(proc)
            first_raw = _read_exact(proc.stdout, probe_bytes)
            if len(first_raw) >= FRAME_BYTES:
                return proc, label, first_raw
        except Exception:
            pass
        if proc is not None:
            try:
                proc.kill()
                proc.wait(timeout=2)
            except Exception:
                pass
            with _active_procs_lock:
                if proc in _active_procs:
                    _active_procs.remove(proc)

    return None, "", b""


def _iter_frame_chunks_pyav_or_cv2(video_path: str):
    """Fallback chunk generator yielding [K, 27, 48, 3] uint8 arrays (K <= 50)."""
    try:
        import av  # type: ignore

        container = av.open(video_path)
        stream = container.streams.video[0]
        stream.thread_type = "AUTO"
        try:
            stream.codec_context.skip_loop_filter = "ALL"
        except Exception:
            pass
        buf: list[np.ndarray] = []
        for frame in container.decode(video=0):
            buf.append(frame.to_ndarray(width=FRAME_W, height=FRAME_H, format="rgb24"))
            if len(buf) == STRIDE_FRAMES:
                yield np.stack(buf, axis=0)
                buf.clear()
        if buf:
            yield np.stack(buf, axis=0)
        container.close()
        return
    except ImportError:
        pass

    import cv2  # type: ignore

    cap = cv2.VideoCapture(video_path)
    if not cap.isOpened():
        raise RuntimeError(f"Failed to open video: {video_path}")
    buf = []
    while True:
        ok, bgr = cap.read()
        if not ok:
            break
        rgb = cv2.cvtColor(cv2.resize(bgr, (FRAME_W, FRAME_H), interpolation=cv2.INTER_AREA), cv2.COLOR_BGR2RGB)
        buf.append(rgb)
        if len(buf) == STRIDE_FRAMES:
            yield np.stack(buf, axis=0)
            buf.clear()
    if buf:
        yield np.stack(buf, axis=0)
    cap.release()


def _iter_frame_chunks_ffmpeg(proc: subprocess.Popen, first_raw: bytes):
    """Yield [K, 27, 48, 3] uint8 arrays from an open FFmpeg rawvideo stdout pipe."""
    chunk_bytes = STRIDE_FRAMES * FRAME_BYTES
    leftover = first_raw
    try:
        while True:
            if len(leftover) < chunk_bytes:
                more = _read_exact(proc.stdout, chunk_bytes - len(leftover))
                if more:
                    leftover += more
            n_full = len(leftover) // FRAME_BYTES
            if n_full == 0:
                break
            use_n = min(STRIDE_FRAMES, n_full)
            use_bytes = use_n * FRAME_BYTES
            arr = np.frombuffer(leftover[:use_bytes], dtype=np.uint8).reshape(use_n, FRAME_H, FRAME_W, 3).copy()
            leftover = leftover[use_bytes:]
            yield arr
            if use_n < STRIDE_FRAMES:
                break
    finally:
        try:
            if proc.stdout:
                proc.stdout.close()
        except Exception:
            pass
        try:
            proc.wait(timeout=3)
        except Exception:
            try:
                proc.kill()
            except Exception:
                pass
        with _active_procs_lock:
            if proc in _active_procs:
                _active_procs.remove(proc)


def stream_predict_scenes(
    model: TransNetV2,
    video_path: str,
    device: torch.device,
    est_frames: int,
    batch_windows: int,
    preopened_stream: tuple[subprocess.Popen | None, str, bytes] | None = None,
) -> tuple[np.ndarray, int, str]:
    """
    Overlapped producer-consumer streaming inference.
    Produces mathematically identical sliding windows (25-frame start/end replication,
    window=100, stride=50, center [25:75]) without buffering the entire video in RAM.
    """
    use_cuda = (device.type == "cuda")
    if preopened_stream is not None:
        proc, backend_label, first_raw = preopened_stream
    else:
        proc, backend_label, first_raw = _open_ffmpeg_stream(video_path, use_cuda=use_cuda)
    if proc is not None:
        chunk_iter = _iter_frame_chunks_ffmpeg(proc, first_raw)
    else:
        backend_label = "PyAV/OpenCV"
        chunk_iter = _iter_frame_chunks_pyav_or_cv2(video_path)

    print(f"STAGE running|{device.type.upper()}|{backend_label}", flush=True)

    # Queue carries tuples: (batch_windows_np [B, 100, 27, 48, 3], valid_counts list[int])
    q: queue.Queue = queue.Queue(maxsize=6)
    producer_err: list[Exception] = []
    total_decoded_ref = [0]

    def producer() -> None:
        try:
            ring = np.empty((0, FRAME_H, FRAME_W, 3), dtype=np.uint8)
            started = False
            last_frame: np.ndarray | None = None
            win_batch: list[np.ndarray] = []
            valid_batch: list[int] = []

            def flush_batch() -> None:
                if win_batch:
                    arr = np.stack(win_batch, axis=0)
                    q.put((arr, list(valid_batch)))
                    win_batch.clear()
                    valid_batch.clear()

            for chunk in chunk_iter:
                if len(chunk) == 0:
                    continue
                total_decoded_ref[0] += len(chunk)
                last_frame = chunk[-1:]
                if not started:
                    start_pad = np.repeat(chunk[:1], 25, axis=0)
                    ring = np.concatenate([start_pad, chunk], axis=0)
                    started = True
                else:
                    ring = np.concatenate([ring, chunk], axis=0)

                while len(ring) >= WINDOW_FRAMES:
                    win_batch.append(ring[:WINDOW_FRAMES].copy())
                    valid_batch.append(STRIDE_FRAMES)
                    ring = ring[STRIDE_FRAMES:]
                    if len(win_batch) >= batch_windows:
                        flush_batch()

            if started and last_frame is not None:
                # Number of real frames still waiting to be predicted inside ring[25:]
                rem_real = max(0, len(ring) - 25)
                if rem_real > 0:
                    n_tail_windows = (rem_real + STRIDE_FRAMES - 1) // STRIDE_FRAMES
                    needed_len = 25 + n_tail_windows * STRIDE_FRAMES + 25
                    pad_cnt = max(0, needed_len - len(ring))
                    if pad_cnt > 0:
                        ring = np.concatenate([ring, np.repeat(last_frame, pad_cnt, axis=0)], axis=0)
                    produced = 0
                    for _ in range(n_tail_windows):
                        win_batch.append(ring[:WINDOW_FRAMES].copy())
                        take = min(STRIDE_FRAMES, rem_real - produced)
                        valid_batch.append(take)
                        produced += take
                        ring = ring[STRIDE_FRAMES:]
                        if len(win_batch) >= batch_windows:
                            flush_batch()
                flush_batch()
        except Exception as exc:
            producer_err.append(exc)
        finally:
            q.put(None)

    t_prod = threading.Thread(target=producer, daemon=True)
    t_prod.start()

    preds: list[np.ndarray] = []
    done_frames = 0
    t0 = time.perf_counter()
    last_report = 0.0

    # FP16 delivers peak 3D-CNN throughput (13,000+ fps on RTX 5070 Ti) with minimal cold start
    amp_dtype = torch.float16

    with torch.inference_mode():
        while True:
            item = q.get()
            if item is None:
                break
            batch_np, valid_counts = item
            batch_t = torch.from_numpy(batch_np)
            if use_cuda:
                batch_t = batch_t.pin_memory().to(device, non_blocking=True)
                with torch.autocast(device_type="cuda", dtype=amp_dtype):
                    one_hot, _ = model(batch_t)
            else:
                one_hot, _ = model(batch_t)

            probs = torch.sigmoid(one_hot.float()).squeeze(-1).cpu().numpy()
            for w_prob, vcnt in zip(probs, valid_counts):
                preds.append(w_prob[25 : 25 + vcnt])
                done_frames += vcnt

            now = time.perf_counter()
            if now - last_report >= 0.12:
                elapsed = max(0.05, now - t0)
                cur_fps = done_frames / elapsed
                tot_est = max(est_frames, done_frames)
                print(f"PROGRESS {done_frames} {tot_est} {cur_fps:.0f}", flush=True)
                last_report = now

    t_prod.join()
    if producer_err:
        raise producer_err[0]
    if not preds:
        raise RuntimeError("No video frames decoded")

    single_frame_preds = np.concatenate(preds, axis=0)
    total_frames = total_decoded_ref[0]
    return single_frame_preds[:total_frames], total_frames, backend_label


def predictions_to_keyframes(probs: np.ndarray, threshold: float = 0.45, min_gap: int = 4) -> list[int]:
    """Convert TransNetV2 per-frame shot-transition probabilities to keyframe start indices."""
    n = len(probs)
    if n == 0:
        return [0]
    cuts = [0]
    in_trans = False
    seg_start = 0
    for i in range(n):
        above = probs[i] >= threshold
        if above and not in_trans:
            in_trans = True
            seg_start = i
        elif not above and in_trans:
            in_trans = False
            peak_offset = int(np.argmax(probs[seg_start:i]))
            kf = min(n - 1, seg_start + peak_offset + 1)
            if kf - cuts[-1] >= min_gap:
                cuts.append(kf)
    if in_trans:
        peak_offset = int(np.argmax(probs[seg_start:n]))
        kf = min(n - 1, seg_start + peak_offset + 1)
        if kf - cuts[-1] >= min_gap:
            cuts.append(kf)
    return cuts


def main() -> int:
    parser = argparse.ArgumentParser(description="Hibiki TransNetV2 streaming keyframe detector")
    parser.add_argument("--video", required=True)
    parser.add_argument("--output", required=True)
    parser.add_argument("--threshold", type=float, default=0.45)
    parser.add_argument("--weights", default="")
    parser.add_argument("--cache-dir", default="")
    parser.add_argument("--require-cuda", action="store_true")
    parser.add_argument("--batch-windows", type=int, default=0)
    args = parser.parse_args()

    try:
        t_start = time.perf_counter()
        has_cuda = torch.cuda.is_available()
        if args.require_cuda and not has_cuda:
            print("ERROR CUDA unavailable in Auto mode", flush=True)
            return 2

        if has_cuda:
            # IMPORTANT: Keep cudnn.benchmark=False! Exhaustive 3D dilated-conv autotuning
            # stalls 30+ seconds on first run while steady-state FP16 throughput is identical (13k+ fps).
            torch.backends.cudnn.benchmark = False
            torch.backends.cuda.matmul.allow_tf32 = True
            torch.backends.cudnn.allow_tf32 = True

        device = torch.device("cuda" if has_cuda else "cpu")
        weights_path = ensure_weights(args.weights or None, args.cache_dir or None)

        # Overlap FFmpeg NVDEC pipeline warm-up & ffprobe metadata check with model loading
        meta_holder: list[tuple[float, int]] = []
        stream_holder: list[tuple[subprocess.Popen | None, str, bytes]] = []

        def _warmup_io() -> None:
            meta_holder.append(probe_video_meta(args.video))
            stream_holder.append(_open_ffmpeg_stream(args.video, use_cuda=has_cuda))

        t_io = threading.Thread(target=_warmup_io, daemon=True)
        t_io.start()

        print(f"STAGE loading_model|{device.type.upper()}", flush=True)
        model = TransNetV2()
        state = torch.load(str(weights_path), map_location="cpu", weights_only=True)
        model.load_state_dict(state)
        model.to(device)
        model.eval()

        t_io.join()
        fps, est_frames = meta_holder[0] if meta_holder else (24000.0 / 1001.0, 1)
        preopened = stream_holder[0] if stream_holder else None
        batch_win = args.batch_windows if args.batch_windows > 0 else (16 if has_cuda else 4)

        probs, total_frames, backend_label = stream_predict_scenes(
            model, args.video, device, est_frames,
            batch_windows=batch_win,
            preopened_stream=preopened,
        )
        keyframes = predictions_to_keyframes(probs, threshold=args.threshold)

        out_path = Path(args.output)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        with open(out_path, "w", encoding="utf-8", newline="\n") as f:
            f.write(f"# keyframe format v1\nFPS {fps:.6f}\n")
            for kf in keyframes:
                f.write(f"{kf}\n")

        elapsed = max(0.01, time.perf_counter() - t_start)
        avg_fps = total_frames / elapsed
        print(f"PROGRESS {total_frames} {total_frames} {avg_fps:.0f}", flush=True)
        print(
            f"DONE keyframes={len(keyframes)} frames={total_frames} device={device.type} "
            f"backend={backend_label} elapsed={elapsed:.2f}s fps={avg_fps:.1f}",
            flush=True,
        )
        return 0
    except Exception as exc:
        print(f"ERROR {exc}", flush=True)
        return 1
    finally:
        _kill_active_procs()


if __name__ == "__main__":
    raise SystemExit(main())
