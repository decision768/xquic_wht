"""Build the fixed 30 fps synthetic video set for the POST benchmark."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

FPS = 30
PROFILES = {"1080p": (1920, 1080, 14), "2k": (2560, 1440, 21), "4k": (3840, 2160, 42)}
PACKET = 188
CLOCK = 90000
MAX_FRAMES = 1800


def encode(ff, font, target, profile, frames):
    width, height, rate = PROFILES[profile]
    face = Path(font).resolve().as_posix().replace(":", r"\:")
    overlay = (
        f"drawtext=fontfile='{face}':fontsize=72:fontcolor=white:"
        "box=1:boxcolor=black@0.80:boxborderw=22:x=80:y=h-150:"
        r"text='POST   /   30 FPS      FRAME %{n}      %{pts\:hms}',"
        f"scale={width}:{height}:flags=bicubic"
    )
    subprocess.run([
        ff, "-nostdin", "-v", "error", "-xerror", "-n",
        "-f", "lavfi", "-i", "testsrc2=size=3840x2160:rate=30",
        "-vf", overlay, "-frames:v", str(frames), "-an",
        "-c:v", "libx264", "-threads", "6", "-preset", "ultrafast",
        "-pix_fmt", "yuv420p", "-bf", "0", "-g", "30", "-sc_threshold", "0",
        "-b:v", f"{rate}M", "-minrate", f"{rate}M", "-maxrate", f"{rate}M",
        "-bufsize", f"{rate}M", "-x264-params", "nal-hrd=cbr:aud=1:repeat-headers=1",
        "-mpegts_start_pid", "256", "-muxdelay", "0", "-f", "mpegts", str(target)
    ], check=True)


def packet_index(path):
    """One video PES per access unit in this single-stream FFmpeg mux."""
    starts = []
    pending = None
    digest = hashlib.sha256()
    offset = 0
    with path.open("rb") as src:
        while True:
            block = src.read(8192 * PACKET)
            if not block:
                break
            if len(block) % PACKET:
                raise ValueError("Incomplete TS packet")
            digest.update(block)
            for j in range(0, len(block), PACKET):
                if block[j] != 0x47 or block[j+1] & 0x80:
                    raise ValueError(f"Invalid TS packet at {offset+j}")
                pid = ((block[j+1] & 31) << 8) | block[j+2]
                # Assign intervening PAT/PMT/SDT to the next frame.
                if pid != 256:
                    if pending is None:
                        pending = offset+j
                    continue
                if block[j+1] & 64:
                    p = j+4
                    if block[j+3] & 32:
                        p += block[p]+1
                    if (p+14 > j+PACKET or block[p:p+4] != b"\0\0\1\xe0"
                            or not block[p+7] & 128):
                        raise ValueError("Expected H.264 PES with PTS")
                    a, b, c, d, e = block[p+9:p+14]
                    pts = ((a & 14) << 29) | (b << 22) | ((c & 254) << 14) | (d << 7) | (e >> 1)
                    starts.append((pending if pending is not None else offset+j, pts))
                pending = None
            offset += len(block)
    if len(starts) != MAX_FRAMES or starts[0][0] != 0:
        raise ValueError(f"Expected 1800 PES records, found {len(starts)}")
    rows = []
    for n, (pos, pts) in enumerate(starts):
        end = starts[n+1][0] if n+1 < len(starts) else offset
        if pts != n * CLOCK // FPS or end <= pos:
            raise ValueError(f"Bad timestamp or offset for frame {n}")
        rows.append((n, pos, end-pos, pts, int(n % FPS == 0)))
    return rows, digest.hexdigest()


def loop_record(rows, frame_id):
    """Map a global frame number to a file slice and continuous benchmark PTS."""
    cycle, local = divmod(frame_id, len(rows))
    _, start, length, pts, key = rows[local]
    return start, length, pts + cycle * len(rows) * CLOCK // FPS, key


def check_loop(path, rows):
    with path.open("rb") as stream:
        for n in range(len(rows)-2, len(rows)+2):
            offset, length, pts, key = loop_record(rows, n)
            stream.seek(offset)
            block = stream.read(length)
            if (len(block) != length or block[:1] != b"\x47"
                    or pts != n*CLOCK//FPS or key != int(n % FPS == 0)):
                raise ValueError(f"Loop boundary mismatch for {path} at {n}")


def decode_check(ff, path, width, height):
    # Decode the whole stream, checking the actual frame type and PTS.
    result = subprocess.run([
        ff, "-nostdin", "-hide_banner", "-nostats", "-xerror", "-threads", "4",
        "-i", str(path), "-vf", "showinfo=checksum=0", "-f", "null", "-"
    ], stderr=subprocess.PIPE, check=True)
    frames = re.findall(rb" n:\s*(\d+) pts:\s*(\d+) .*? s:(\d+)x(\d+) .*?iskey:(\d+) type:(\w)",
                        result.stderr)
    if len(frames) != MAX_FRAMES:
        raise ValueError(f"Decoded {len(frames)} frames in {path}")
    for i, (num, pts, w, h, key, kind) in enumerate(frames):
        if (tuple(map(int, (num, pts, w, h, key))) !=
                (i, i*CLOCK//FPS, width, height, int(i % FPS == 0))
                or kind != (b"I" if i % FPS == 0 else b"P")):
            raise ValueError(f"Unexpected frame {i} in {path}")


def catalog(ff, directory, verify=False):
    profiles = {}
    for name, (width, height, rate) in PROFILES.items():
        video = directory / (name + ".ts")
        index = video.with_suffix(".idx")
        rows, digest = packet_index(video)
        check_loop(video, rows)
        decode_check(ff, video, width, height)
        data = ("frame_id,offset_bytes,length_bytes,pts_90k,keyframe\n" +
                "".join(",".join(map(str, row)) + "\n" for row in rows)).encode("ascii")
        if verify:
            if index.read_bytes() != data:
                raise ValueError(f"Index mismatch: {index}")
        else:
            index.write_bytes(data)
        size = video.stat().st_size
        profiles[name] = dict(width=width, height=height, video=video.name, index=index.name,
                              frames=len(rows), keyframes=sum(r[4] for r in rows),
                              target_video_mbps=rate, ts_bytes=size,
                              actual_ts_mbps=round(size*8*FPS/MAX_FRAMES/1e6, 6),
                              max_record_bytes=max(r[2] for r in rows),
                              sha256=digest, index_sha256=hashlib.sha256(data).hexdigest())
        print(name, profiles[name], flush=True)
    manifest = dict(version=1, source="FFmpeg testsrc2 3840x2160", codec="H.264",
                    container="MPEG-TS", audio=False, fps=FPS, gop=FPS, b_frames=0,
                    duration_s=MAX_FRAMES//FPS, pts_hz=CLOCK, profiles=profiles)
    out = directory / "manifest.json"
    if verify:
        if json.loads(out.read_text(encoding="utf8")) != manifest:
            raise ValueError("Manifest mismatch")
    else:
        out.write_text(json.dumps(manifest, indent=2)+"\n", encoding="utf8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, default=Path("output/video"))
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--font", default=("C:/Windows/Fonts/consolab.ttf" if os.name == "nt"
                                         else "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf"))
    parser.add_argument("--verify", action="store_true", help="Check all files without writing")
    args = parser.parse_args()
    if args.verify:
        catalog(args.ffmpeg, args.output, True)
        return
    if args.output.exists():
        parser.error("Choose a new --output directory or use --verify")
    if not Path(args.font).is_file():
        parser.error("Specify an existing font file with --font")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output.parent) as tmp:
        stage = Path(tmp) / "video"
        stage.mkdir()
        for name in PROFILES:
            encode(args.ffmpeg, args.font, stage / (name+".ts"), name, MAX_FRAMES)
        catalog(args.ffmpeg, stage)
        stage.rename(args.output)


if __name__ == "__main__":
    main()
