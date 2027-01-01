#!/usr/bin/env python3
"""
Aegisub-Hibiki TransNetV2 GPU/CPU Keyframe Detector.

Self-contained PyTorch runner based on official soCzech/TransNetV2 (MIT License).
Streams 48x27 RGB24 frames via PyAV (or OpenCV fallback), runs sliding-window 3D-CNN
shot-boundary inference on CUDA (or CPU), and writes standard `# keyframe format v1`.
"""

from __future__ import annotations

import argparse
import os
import sys
import urllib.request
from pathlib import Path

import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F


WEIGHTS_FILENAME = "transnetv2-pytorch-weights.pth"
WEIGHTS_URLS = [
    "https://huggingface.co/MiaoshouAI/transnetv2-pytorch-weights/resolve/main/transnetv2-pytorch-weights.pth",
    "https://hf-mirror.com/MiaoshouAI/transnetv2-pytorch-weights/resolve/main/transnetv2-pytorch-weights.pth",
]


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

    print("STAGE Downloading TransNetV2 weights...", flush=True)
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


def decode_frames_48x27(video_path: str) -> tuple[np.ndarray, float]:
    """Decode video frames directly to [N, 27, 48, 3] uint8 RGB via PyAV (fast) or OpenCV."""
    try:
        import av  # type: ignore

        container = av.open(video_path)
        stream = container.streams.video[0]
        stream.thread_type = "AUTO"
        try:
            stream.codec_context.skip_loop_filter = "ALL"
        except Exception:
            pass
        fps = float(stream.average_rate) if stream.average_rate else 23.976
        est = stream.frames or 0
        if est <= 0 and container.duration:
            est = max(1, int((container.duration / 1_000_000.0) * fps))
        est = max(1, est)

        print("STAGE Decoding video frames...", flush=True)
        frames: list[np.ndarray] = []
        idx = 0
        for frame in container.decode(video=0):
            rgb = frame.to_ndarray(width=48, height=27, format="rgb24")
            frames.append(rgb)
            idx += 1
            if idx % 120 == 0:
                print(f"PROGRESS {idx // 2} {est}", flush=True)
        container.close()
        if not frames:
            raise RuntimeError("No video frames decoded")
        return np.stack(frames, axis=0), fps
    except ImportError:
        pass

    import cv2  # type: ignore

    cap = cv2.VideoCapture(video_path)
    if not cap.isOpened():
        raise RuntimeError(f"Failed to open video: {video_path}")
    fps = float(cap.get(cv2.CAP_PROP_FPS) or 23.976)
    est = max(1, int(cap.get(cv2.CAP_PROP_FRAME_COUNT) or 1))
    print("STAGE Decoding video frames (OpenCV)...", flush=True)
    frames = []
    idx = 0
    while True:
        ok, bgr = cap.read()
        if not ok:
            break
        rgb = cv2.cvtColor(cv2.resize(bgr, (48, 27), interpolation=cv2.INTER_AREA), cv2.COLOR_BGR2RGB)
        frames.append(rgb)
        idx += 1
        if idx % 120 == 0:
            print(f"PROGRESS {idx // 2} {est}", flush=True)
    cap.release()
    if not frames:
        raise RuntimeError("No video frames decoded")
    return np.stack(frames, axis=0), fps


def predict_scenes(
    model: TransNetV2,
    frames: np.ndarray,
    device: torch.device,
    batch_windows: int = 8,
) -> np.ndarray:
    """Sliding-window TransNetV2 inference (window=100, stride=50, central 50 valid)."""
    n_frames = len(frames)
    no_padded_frames_start = 25
    no_padded_frames_end = 25 + 50 - (n_frames % 50 if n_frames % 50 != 0 else 50)

    start_pad = np.repeat(frames[:1], no_padded_frames_start, axis=0)
    end_pad = np.repeat(frames[-1:], no_padded_frames_end, axis=0)
    padded = np.concatenate([start_pad, frames, end_pad], axis=0)

    windows = [padded[i : i + 100] for i in range(0, len(padded) - 50, 50)]
    preds: list[np.ndarray] = []

    print(f"STAGE Running TransNetV2 ({device.type.upper()})...", flush=True)
    use_amp = (device.type == "cuda")
    with torch.inference_mode():
        for start in range(0, len(windows), batch_windows):
            batch_np = np.stack(windows[start : start + batch_windows], axis=0)
            batch_t = torch.from_numpy(batch_np).to(device, non_blocking=True)
            if use_amp:
                with torch.autocast(device_type="cuda", dtype=torch.float16):
                    one_hot, _ = model(batch_t)
            else:
                one_hot, _ = model(batch_t)
            probs = torch.sigmoid(one_hot.float()).squeeze(-1).cpu().numpy()
            for w_prob in probs:
                preds.append(w_prob[25:75])
            done_frames = min(n_frames, (start + len(probs)) * 50)
            print(f"PROGRESS {n_frames // 2 + done_frames // 2} {n_frames}", flush=True)

    single_frame_preds = np.concatenate(preds, axis=0)[:n_frames]
    return single_frame_preds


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
            # Pick the peak transition frame inside [seg_start, i-1]; shot starts on peak+1 (clamped)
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
    parser = argparse.ArgumentParser(description="Hibiki TransNetV2 keyframe detector")
    parser.add_argument("--video", required=True)
    parser.add_argument("--output", required=True)
    parser.add_argument("--threshold", type=float, default=0.45)
    parser.add_argument("--weights", default="")
    parser.add_argument("--cache-dir", default="")
    parser.add_argument("--require-cuda", action="store_true")
    args = parser.parse_args()

    try:
        has_cuda = torch.cuda.is_available()
        if args.require_cuda and not has_cuda:
            print("ERROR CUDA unavailable in Auto mode", flush=True)
            return 2

        device = torch.device("cuda" if has_cuda else "cpu")
        weights_path = ensure_weights(args.weights or None, args.cache_dir or None)

        print(f"STAGE Loading TransNetV2 ({device.type.upper()})...", flush=True)
        model = TransNetV2()
        state = torch.load(str(weights_path), map_location="cpu", weights_only=True)
        model.load_state_dict(state)
        model.to(device)
        model.eval()

        frames, fps = decode_frames_48x27(args.video)
        probs = predict_scenes(model, frames, device, batch_windows=16 if has_cuda else 4)
        keyframes = predictions_to_keyframes(probs, threshold=args.threshold)

        out_path = Path(args.output)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        with open(out_path, "w", encoding="utf-8", newline="\n") as f:
            f.write(f"# keyframe format v1\nFPS {fps:.6f}\n")
            for kf in keyframes:
                f.write(f"{kf}\n")

        print(f"PROGRESS {len(frames)} {len(frames)}", flush=True)
        print(f"DONE keyframes={len(keyframes)} frames={len(frames)} device={device.type}", flush=True)
        return 0
    except Exception as exc:
        print(f"ERROR {exc}", flush=True)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
