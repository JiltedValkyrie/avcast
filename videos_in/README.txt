Drop any video files here (.mp4, .mkv, .mov, .avi, .webm, .mpg, .mpeg, .m2v)
and run ONE command from the repo root:

    python3 tools/prepare_videos.py

AVCast will automatically:
  1. Probe each video's resolution, display aspect ratio, fps, and bitrate.
  2. Cap resolution and bitrate to fit Dreamcast's 33.3 ms (30 fps) frame budget.
  3. Encode Dreamcast-ready files into assets/videos/ (originals here are untouched).
  4. Generate assets/videos/PLAYLIST.TXT ready for `python3 tools/build.py`.

All media files placed in this folder are gitignored.
