#!/usr/bin/env python3
"""The holiday songs pack, fw/personal/songs.bin (gitignored, like the other private files).

    python3 tools/song.py --bayram <your copy of the song> --start 0:42 --len 25 [--midsommar <file> --start ...]

Clip 0 plays on the first day of each Ramazan and Kurban Bayramı, clip 1 (optional) on Midsommarafton; without
clip 1 the toy plays its own square-wave Små grodorna. The audio comes from a file you supply (a song you own):
nothing is downloaded, and the pack never goes into the repository. Each cut fades in (0.4 s, cubic, so it swells up from nothing) and out (0.6 s), is
levelled (EBU R128), and is stored as 16 kHz mono Opus, the toy's one decoder: music sounds a little dull at
that rate, but it fits. Then upload the private files as usual: pio run -d fw -t uploadfs.
"""
import argparse, sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import voice  # noqa: E402  (ffmpeg, ogg_samples, pack: the same Opus/Ogg layout as the voice packs)

ROOT = Path(__file__).resolve().parent.parent
MUSIC = ["-c:a", "libopus", "-b:a", "32k", "-vbr", "on", "-application", "audio", "-frame_duration", "20",
         "-map_metadata", "-1", "-fflags", "+bitexact", "-flags:a", "+bitexact", "-f", "ogg"]


def seconds(s):
    """'42', '0:42' or '1:02.5' -> seconds."""
    out = 0.0
    for part in s.split(":"):
        out = out * 60 + float(part)
    return out


def cut(path, start, length, fade_in=0.4, fade_out=0.6):
    if not 3 <= length <= 60: raise SystemExit("--len: 3 to 60 seconds")
    # a cubic fade-in: the default linear one is near full level after 0.2 s and sounds like a hard start
    af = ("loudnorm=I=-16:TP=-1.5:LRA=11,aresample=16000,"
          f"afade=t=in:d={fade_in}:curve=cub,afade=t=out:st={length - fade_out}:d={fade_out}")
    clip = voice.ffmpeg(["-ss", str(start), "-t", str(length), "-i", str(path), "-vn", "-ac", "1", "-af", af,
                         *MUSIC, "pipe:1"], b"")
    voice.ogg_samples(clip)                # what the toy's reader accepts, or stop here
    return clip


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bayram", required=True, help="audio file for the bayram song (clip 0)")
    ap.add_argument("--start", required=True, action="append", help="where each cut starts (once per file, in order)")
    ap.add_argument("--len", required=True, action="append", type=float, help="seconds (once per file, in order)")
    ap.add_argument("--midsommar", help="audio file for Midsommar (clip 1, optional)")
    ap.add_argument("--out", default=str(ROOT / "fw/personal/songs.bin"))
    a = ap.parse_args()
    files = [a.bayram] + ([a.midsommar] if a.midsommar else [])
    if len(a.start) != len(files) or len(a.len) != len(files): raise SystemExit("one --start and --len per file")
    clips = [cut(f, seconds(s), n) for f, s, n in zip(files, a.start, a.len)]
    secs = sum(voice.ogg_samples(c) for c in clips) / voice.RATE
    out, data = Path(a.out), voice.pack(clips, len(clips))
    out.parent.mkdir(exist_ok=True)
    out.write_bytes(data)
    print(f"ok {out} {len(data) // 1024} KB, {len(clips)} song(s), {secs:.0f} s")


if __name__ == "__main__":
    main()
