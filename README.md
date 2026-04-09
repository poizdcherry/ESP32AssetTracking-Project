# Zone Tracker

A WiFi fingerprinting-based zone detection system for any environments. This project uses a Freenove ESP32-S3 WROOM to determine which room or zone a device is in using your existing WiFi infrastructure. This project is based on hospital asset tracking, a project in my ES1050 design class at Western University.

## How It Works

The ESP32 scans nearby WiFi access points every 2 seconds and compares their signal strengths against stored room "fingerprints." The best match becomes the current zone, shown on an LCD display and synced to a backend server.

## Hardware [Need to install]
- [Freenove ESP32-S3 WROOM](https://github.com/Freenove/Freenove_ESP32_S3_WROOM_Board)
- 16x2 I2C LCD display (address `0x27`, SDA=GPIO8, SCL=GPIO9)

## Project Structure

```
Asset Tracking/
├── src/
│   ├── main.cpp       # ESP32 firmware
│   └── server.py      # Python Flask backend
├── platformio.ini     # PlatformIO build config
└── requirements.txt   # Python dependencies
```

## Setup and Process

### 1. Flash the ESP32

1. Install [PlatformIO](https://platformio.org/) (VS Code extension recommended)
2. Open the `Asset Tracking/` folder in VS Code
3. Connect the ESP32 via USB and click **Upload**

### 2. Configure WiFi & Server

On first boot (or after a WiFi reset), the ESP32 creates a setup hotspot:

- **Network:** `ZoneTracker-Setup`
- Connect and navigate to `192.168.4.1`
- Enter your WiFi credentials, server URL, and API key
- The device restarts and connects

### 3. Run the Python Server

```bash
cd "Asset Tracking"
pip install -r requirements.txt
export API_KEY=your_secret_key   # Windows: set API_KEY=your_secret_key
python src/server.py
```

The server listens on port `5000` and accepts POST requests at `/api`.

## Using the Web UI

Once running, the ESP32 hosts a local web interface at `192.168.1.1` (password: `stjoes`).

| Page | What it does |
|------|-------------|
| **Current Zone** | Shows the live detected zone, updates every 7s |
| **Top Access Points** | Lists the strongest APs currently seen |
| **Calibrate** | Record a room fingerprint — stand in the room, type its name, press Record |
| **Calibrated Rooms** | View and delete saved room fingerprints |
| **Reset WiFi** | Clear credentials and restart the setup portal |

**Calibration tip:** Record each room 3-5 times from different spots for better accuracy.

## API

The ESP32 POSTs to your server URL on every scan:

```json
{
  "device_id": "AA:BB:CC:DD:EE:FF",
  "zone": "Room 2445",
  "uptime_ms": 123456,
  "aps": [
    { "bssid": "AA:BB:CC:DD:EE:FF", "rssi": -55 }
  ]
}
```

Requests are authenticated with `Authorization: Bearer <API_KEY>`.
