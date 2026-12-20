# NUC Display Dashboard

A high-performance, bare-metal dashboard system for Intel NUC devices, built directly on the Linux DRM/KMS stack.

## Objective
To create a zero-overhead, ultra-low resource dashboard that utilizes native Intel hardware features for 3D graphics and video playback without the need for an X server or Wayland compositor.

---

## 🛠 Installation & Deployment

### 1. Automated Installation
The project includes a comprehensive installation script that handles dependencies, permissions, and service setup.

```bash
# Clone the repository
git clone https://github.com/arunj123/nuc_display.git
cd nuc_display

# Run the installer
chmod +x scripts/install.sh
./scripts/install.sh
```

**What this script does:**
- Installs all system dependencies (FFmpeg, DRM, ALSA, FreeType, libjpeg/libpng, libcurl, etc.).
- Adds your user to critical hardware groups (`video`, `render`, `audio`, `plugdev`, `input`).
- Builds the project in Release mode using CMake.
- Installs and enables the `nuc_display.service` for automatic startup on boot.

### 2. Manual Build
If you prefer to build manually:
```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
sudo systemctl restart nuc_display
```

---

## ⚙️ Configuration (`config.json`)

The application is configured via `config.json`. A default file is generated on first run.

### Global Settings
- `location`: Set your address. If `lat`/`lon` are `0.0`, it will auto-geocode on first launch.
- `stocks`: Array of stock objects with `symbol`, `name`, and `currency_symbol`.

### Multi-Region Video Configuration
The dashboard supports multiple, independent hardware-accelerated video streams. Playlist entries support either object items with per-item source cropping (`path`, `src_x`, `src_y`, `src_w`, `src_h`) or plain string path shorthand.

```json
{
    "videos": [
        {
            "enabled": true,
            "x": 0.70, "y": 0.03, "w": 0.25, "h": 0.20,
            "playlists": [
                { "path": "assets/media/sample.mp4", "src_x": 0.0, "src_y": 0.0, "src_w": 1.0, "src_h": 1.0 }
            ],
            "audio_enabled": true,
            "audio_device": "default"
        },
        {
            "enabled": true,
            "x": 0.03, "y": 0.80, "w": 0.30, "h": 0.15,
            "playlists": ["tests/sample_no_audio.mp4"],
            "audio_enabled": false
        }
    ]
}
```

| Field | Description |
| :--- | :--- |
| `x, y, w, h` | Destination normalized coordinates (0.0 to 1.0) on the display. |
| `playlists` | Array of playlist item objects (`path` + optional `src_x`, `src_y`, `src_w`, `src_h` crop region) or plain path strings. |
| `audio_enabled` | Enable/Disable ALSA audio for this region. |
| `audio_device` | ALSA device name (e.g., `default`, `plughw:0,3`). |

---

## 🔄 CI/CD Deployment

GitHub Actions (`.github/workflows/build.yml`) runs two stages:
- `build_and_test_cloud` (`ubuntu-latest`): builds Debug & Release, runs CTest unit/mock tests, and checks for memory leaks via Valgrind.
- `hardware_regression_nuc` (`self-hosted` on `master` push or manual `workflow_dispatch`): runs unit, Valgrind, and on-target hardware integration tests, builds Release binaries (`nuc_display` and `screenshot_tool`), deploys atomically while preserving existing production `config.json`, restarts `nuc_display.service`, and verifies service health.

---

## 🌐 Web Configuration Portal

The application offers an embedded, premium web portal to manage settings, adjust coordinates, inspect screen layouts, and execute remote commands.

### Running the Web Server
To launch the dashboard with the web server enabled, pass the `--http-server` flag:
```bash
./build/nuc_display --http-server
```
You can customize the port using the `--http-port` option (defaults to `8080`):
```bash
./build/nuc_display --http-server --http-port 8080
```

### Key Features
- **Real-Time Layout Preview**: A visual 16:9 canvas representing the screen, showing the exact position, size, and drawing order (z-index) of your active video and camera regions.
- **Double Range Sliders**: Adjust layout dimensions and cropping areas visually.
- **Dynamic Configuration**: Edit location coordinates, geocode addresses via Open-Meteo, add/remove stock tickers, change RSS news sources, manage video playlists, and configure camera inputs.
- **Duplicate Key Validation**: Detects and highlights overlapping keyboard shortcut assignments client-side before saving.
- **Virtual Remote Control**: Send keystrokes directly to the display engine to navigate stocks, chart intervals, play/pause videos, and toggle layout groups.

---

## 🖥 Service Management

The application runs as a systemd service, ensuring high availability.

```bash
# Check status and health metrics
systemctl status nuc_display

# View real-time logs (including performance snapshots)
journalctl -u nuc_display -f

# Restart the engine
sudo systemctl restart nuc_display
```

### Stock & Media Key Bindings
Configure keyboard, BLE/USB HID Consumer Control media buttons, mouse clicks/scroll wheels, presentation keys, or `Ctrl`/`Alt`/`Win` shortcuts to control videos and manually cycle stocks/charts in `config.json`:

```json
{
    "stock_keys": {
        "next_stock": "dot",
        "prev_stock": "comma",
        "next_chart": "equal",
        "prev_chart": "minus"
    }
}
```

| Key | Action |
| :--- | :--- |
| `prev_stock` / `next_stock` | Cycle through configured stock symbols |
| `prev_chart` / `next_chart` | Cycle through chart timeframes |

**Supported Key Categories (for `global_keys`, `stock_keys`, `videos[].start_trigger`, and `videos[].keys`):**
- **Camera & Media (Consumer Control):** `volume_up`, `volume_down`, `mute`, `play_pause`, `next_track`, `prev_track`, `browser_back`, `browser_forward`
- **Scrolling & Mouse (Wheel & Clicks):** `scroll_up`, `scroll_down`, `scroll_up_fast`, `scroll_down_fast`, `scroll_left`, `scroll_right`, `mouse_left`, `mouse_right`, `mouse_middle`
- **Navigation & Presentation Keys:** `space`, `enter`, `esc`, `tab`, `backspace`, `up`, `down`, `left`, `right`, `pageup`, `pagedown`, `home`, `end`, `f5`, `f`, `print_screen`
- **Keyboard Shortcuts:** `ctrl+c`, `ctrl+v`, `ctrl+x`, `ctrl+z`, `ctrl+y`, `ctrl+a`, `ctrl+s`, `ctrl+f`, `ctrl+equal` (`Ctrl + +`), `ctrl+minus` (`Ctrl + -`), `ctrl+0`, `ctrl+t`, `ctrl+w`, `ctrl+shift+t`, `ctrl+tab`, `ctrl+shift+tab`, `alt+tab`, `win+d`, `win+l`, `win+shift+s`
- **Standard Keys:** `a`–`z`, `0`–`9`, `f1`–`f12`, `minus`, `equal`, `comma`, `dot`, `slash`

**Available Timeframes:** 1D, 5D, 1M, 3M, 6M, YTD, 1Y

The first key press switches from auto-cycling to manual mode.

### Performance Monitoring
The engine logs hardware stats every 30 seconds:
`[Perf] CPU: 35% | RAM: 270MB | GPU: 100/700 MHz | Temp: 48°C | Uptime: 3600s`

---

## 📸 Headless Screenshots

Since there is no window manager, manual screenshots require a signal:

```bash
# Build the utility
cmake --build build --target screenshot_tool

# Trigger a capture on the running service
./build/screenshot_tool
```
This saves a PNG to `manual_screenshot.png`.

---

## 📜 Video Credits
This project uses samples from the Blender Foundation and other open sources. See [tests/samples/CREDITS.md](tests/samples/CREDITS.md) for full attributions.

## ⚖️ License
[Insert License Here - e.g., MIT]
