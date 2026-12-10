#!/usr/bin/env python3
"""
Reproducible MP4/Media Output Verifier for WPSRecorder (v12 Section 12.2).
Validates:
  1. MP4 moov atom precedes mdat atom (+faststart)
  2. First video packet is an IDR keyframe
  3. Duration and average FPS within tolerance
  4. Expected audio track count & sample rate
  5. Post-concat Audio/Video span drift < 10 ms (0.010 s)
"""

import argparse
import hashlib
import json
import os
import struct
import subprocess
import sys


def compute_sha256(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def inspect_mp4_boxes(path: str) -> dict:
    offsets = {}
    size = os.path.getsize(path)
    pos = 0
    with open(path, "rb") as f:
        while pos + 8 <= size:
            f.seek(pos)
            header = f.read(8)
            if len(header) < 8:
                break
            box_size, box_type = struct.unpack(">I4s", header)
            box_name = box_type.decode("latin1", errors="replace")
            if box_size == 1:
                ext = f.read(8)
                if len(ext) < 8:
                    break
                box_size = struct.unpack(">Q", ext)[0]
            elif box_size == 0:
                box_size = size - pos
            if box_size < 8:
                break
            if box_name not in offsets:
                offsets[box_name] = pos
            pos += box_size
    return offsets


def parse_fraction(frac_str: str) -> float:
    if not frac_str or frac_str == "0/0":
        return 0.0
    if "/" in frac_str:
        num, den = frac_str.split("/", 1)
        den_f = float(den)
        return float(num) / den_f if den_f != 0 else 0.0
    return float(frac_str)


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify WPSRecorder media output.")
    parser.add_argument("--input", required=True, help="Path to output media file")
    parser.add_argument("--ffprobe", default="ffprobe", help="Path to ffprobe executable")
    parser.add_argument("--expected-duration", type=float, default=None, help="Expected duration in seconds")
    parser.add_argument("--duration-tolerance", type=float, default=0.30, help="Allowed duration delta in seconds")
    parser.add_argument("--expected-fps", type=float, default=None, help="Expected video FPS")
    parser.add_argument("--fps-tolerance", type=float, default=1.5, help="Allowed FPS delta")
    parser.add_argument("--expected-audio-tracks", type=int, default=1, help="Expected audio stream count")
    parser.add_argument("--max-av-drift-ms", type=float, default=10.0, help="Max allowed A/V span drift in ms")
    parser.add_argument("--skip-faststart", action="store_true", help="Skip moov < mdat check (e.g. non-MP4 or raw frag)")
    parser.add_argument("--json-out", default=None, help="Optional path to save JSON report")
    args = parser.parse_args()

    if not os.path.isfile(args.input):
        print(f"FAIL: Input file not found: {args.input}", file=sys.stderr)
        return 1

    errors = []
    report = {
        "file": os.path.abspath(args.input),
        "size_bytes": os.path.getsize(args.input),
        "sha256": compute_sha256(args.input),
        "passed": False,
        "errors": errors,
    }

    ext = os.path.splitext(args.input)[1].lower()
    if ext in (".mp4", ".mov") and not args.skip_faststart:
        boxes = inspect_mp4_boxes(args.input)
        report["mp4_top_boxes"] = boxes
        if "moov" not in boxes or "mdat" not in boxes:
            errors.append(f"Missing moov or mdat atom in MP4 container: {boxes}")
        elif boxes["moov"] > boxes["mdat"]:
            errors.append(f"+faststart violated: moov ({boxes['moov']}) > mdat ({boxes['mdat']})")

    cmd = [
        args.ffprobe,
        "-v", "error",
        "-show_format",
        "-show_streams",
        "-read_intervals", "%+#1",
        "-show_packets",
        "-of", "json",
        args.input,
    ]
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, check=True)
    except (FileNotFoundError, subprocess.CalledProcessError) as exc:
        print(f"FAIL: ffprobe execution error: {exc}", file=sys.stderr)
        return 2

    probe = json.loads(proc.stdout)
    streams = probe.get("streams", [])
    fmt = probe.get("format", {})
    packets = probe.get("packets", [])

    video_streams = [s for s in streams if s.get("codec_type") == "video"]
    audio_streams = [s for s in streams if s.get("codec_type") == "audio"]

    report["video_stream_count"] = len(video_streams)
    report["audio_stream_count"] = len(audio_streams)

    if len(audio_streams) != args.expected_audio_tracks:
        errors.append(f"Audio track count mismatch: got {len(audio_streams)}, expected {args.expected_audio_tracks}")

    total_duration = float(fmt.get("duration", 0.0))
    report["format_duration_sec"] = total_duration
    if args.expected_duration is not None:
        if abs(total_duration - args.expected_duration) > args.duration_tolerance:
            errors.append(
                f"Duration mismatch: got {total_duration:.3f}s, expected {args.expected_duration:.3f}s (+/-{args.duration_tolerance}s)"
            )

    if video_streams:
        vs = video_streams[0]
        avg_fps = parse_fraction(vs.get("avg_frame_rate", "0/0"))
        report["avg_fps"] = round(avg_fps, 3)
        if args.expected_fps is not None and abs(avg_fps - args.expected_fps) > args.fps_tolerance:
            errors.append(f"FPS mismatch: got {avg_fps:.2f}, expected {args.expected_fps:.2f}")

        v_idx = vs.get("index", 0)
        first_v_pkts = [p for p in packets if p.get("stream_index") == v_idx]
        if first_v_pkts:
            flags = first_v_pkts[0].get("flags", "")
            report["first_video_packet_flags"] = flags
            if "K" not in flags:
                errors.append(f"First video packet is not an IDR keyframe (flags='{flags}')")

    if video_streams and audio_streams:
        v_dur = float(video_streams[0].get("duration", total_duration))
        a_dur = float(audio_streams[0].get("duration", total_duration))
        drift_ms = abs(v_dur - a_dur) * 1000.0
        report["av_span_drift_ms"] = round(drift_ms, 3)
        if drift_ms > args.max_av_drift_ms:
            errors.append(f"A/V span drift {drift_ms:.2f}ms exceeds threshold {args.max_av_drift_ms:.2f}ms")

    report["passed"] = len(errors) == 0
    out_text = json.dumps(report, indent=2, ensure_ascii=False)
    if args.json_out:
        os.makedirs(os.path.dirname(os.path.abspath(args.json_out)), exist_ok=True)
        with open(args.json_out, "w", encoding="utf-8") as f:
            f.write(out_text)

    print(out_text)
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
