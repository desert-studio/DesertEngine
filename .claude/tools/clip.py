"""Glue a run folder's burst series (<stem>_<N>.png) into one mp4 for the owner.

usage: python .claude/tools/clip.py <run folder> <out.mp4> [stem ...] [--fps 24]
No stems: every series in the folder, in name order. ffmpeg comes from the imageio-ffmpeg package.
"""
import re, shutil, subprocess, sys, tempfile
from pathlib import Path
import imageio_ffmpeg

def main(argv):
    fps = 24
    if "--fps" in argv:
        i = argv.index("--fps"); fps = int(argv[i + 1]); del argv[i:i + 2]
    if len(argv) < 2:
        print(__doc__); return 2
    run, out, stems = Path(argv[0]), Path(argv[1]), argv[2:]
    series = {}
    for p in run.glob("*_*.png"):
        m = re.fullmatch(r"(.+)_(\d+)\.png", p.name)
        if m: series.setdefault(m.group(1), []).append((int(m.group(2)), p))
    stems = stems or sorted(series)
    missing = [s for s in stems if s not in series]
    if missing:
        print(f"[clip] no series {missing} in {run}; have {sorted(series)}"); return 1
    with tempfile.TemporaryDirectory() as tmp:
        n = 0
        for s in stems:
            for _, p in sorted(series[s]):
                shutil.copy(p, Path(tmp) / f"{n:05d}.png"); n += 1
        out.parent.mkdir(parents=True, exist_ok=True)
        rc = subprocess.run([imageio_ffmpeg.get_ffmpeg_exe(), "-y", "-loglevel", "error", "-framerate", str(fps),
                             "-i", str(Path(tmp) / "%05d.png"), "-vf", "scale=1280:-2", "-pix_fmt", "yuv420p",
                             "-c:v", "libx264", "-crf", "20", str(out)]).returncode
    print(f"[clip] {out}: {n} frames, {stems}, {fps} fps" if rc == 0 else f"[clip] ffmpeg rc={rc}")
    return rc

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
