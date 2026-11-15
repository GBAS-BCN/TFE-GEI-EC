# Importing custom sprites

Sprites are indexed 64x64 CSV files. Each row contains 64 comma-separated
palette indices (`0` through `7`), and each file is one animation frame.

Generate the firmware header with:

```powershell
python tools\sprite_to_header.py assets\my_idle_0.csv assets\my_idle_1.csv assets\my_idle_2.csv assets\my_smile.csv --output main\sprite_frames.h
```

The frame order is:

1. Idle frame 0
2. Idle frame 1
3. Idle frame 2
4. Touch/smile frame

Palette indices correspond to the `PALETTE` table in
[`main/main.cpp`](../main/main.cpp). Keep index `0` as the transparent-looking
background color and use indices `1` through `7` for sprite details.

The generated `main/sprite_frames.h` is compiled into flash; no SD card,
filesystem, image decoder, or runtime asset loading is required.
