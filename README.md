# TunnelIt

Reverse tunnel for an ESP32 (like ngrok). The ESP32 dials out to a relay you host
(e.g. on Render); visitors open the relay's URL and their requests are pushed down
the ESP32's open connection.

```
TunnelIt/
├── README.md
├── render.yaml                 optional Render blueprint
├── .gitignore
├── relay/                      Node.js relay server (deploy this)
│   ├── package.json
│   ├── package-lock.json
│   ├── server.js
│   ├── protocol.js
│   └── test/fake-device.js     pretend ESP32 for testing without hardware
└── firmware-arduino/           ESP32 sketch (build with arduino-cli)
    ├── firmware-arduino.ino
    ├── tunnel.cpp
    ├── tunnel.h
    ├── config.h                your Wi-Fi / relay host / token (git-ignored)
    └── .gitignore
```

## 1. Test the relay locally (no hardware)

```bash
cd relay
npm install
npm run dev          # terminal 1: "relay listening on 8080"
npm run fake         # terminal 2: "registered: { host: 'device1.localhost' }"
curl -H "Host: device1.localhost" http://localhost:8080/hello    # terminal 3
```
On Windows PowerShell use `curl.exe` instead of `curl`.

## 2. Deploy the relay on Render (no domain needed)

1. Push this repo to GitHub.
2. Generate a device token:
   `node -e "console.log(require('crypto').randomBytes(32).toString('hex'))"`
3. Render > New > Web Service > pick the repo, then set:
   - Root Directory: `relay`
   - Build Command: `npm install`
   - Start Command: `npm start`
   - Health Check Path: `/healthz`
   - Instances: 1 (the tunnel registry lives in memory)
4. Environment variables:
   - `DEVICES`        = `{"device1":"<your token>"}`
   - `DEFAULT_DEVICE` = `device1`   (sends every visitor request to that device)
   - `VISITOR_AUTH`   = `user:password`  (recommended: login in front of your ESP32)
   - `NODE_VERSION`   = `20`
5. After deploy you get `https://<name>.onrender.com`.
   Test: `RELAY_URL=wss://<name>.onrender.com/tunnel DEVICE_TOKEN=<token> npm run fake`
   (PowerShell: set `$env:RELAY_URL` and `$env:DEVICE_TOKEN` first), then open the URL.

Free tier note: the service sleeps after ~15 min idle and takes up to a minute to wake.
The ESP32 retries every 5 s, so it reconnects by itself.

With a domain later: set `BASE_DOMAIN=tunnel.yourdomain.com`, add a wildcard custom
domain in Render, and `device1.tunnel.yourdomain.com` routes to `device1`.

## 3. Build and flash the ESP32 with arduino-cli (Raspberry Pi)

One-time setup:
```bash
arduino-cli config init
arduino-cli config add board_manager.additional_urls https://espressif.github.io/arduino-esp32/package_esp32_index.json
arduino-cli core update-index
arduino-cli core install esp32:esp32
arduino-cli lib install "WebSockets" "ArduinoJson"
sudo usermod -a -G dialout $USER        # then log out and back in
```

Edit `firmware-arduino/config.h`:
- `WIFI_SSID`, `WIFI_PASS`
- `RELAY_HOST` (host only, e.g. `tunnelit-xxxx.onrender.com`)
- `DEVICE_TOKEN` (same token as in Render's `DEVICES`)

Build, flash, watch logs (change the board in --fqbn if needed:
`esp32:esp32:esp32s3`, `esp32:esp32:esp32c3`):
```bash
arduino-cli board list                  # find the port, e.g. /dev/ttyUSB0
arduino-cli compile --fqbn esp32:esp32:esp32 firmware-arduino
arduino-cli upload  -p /dev/ttyUSB0 --fqbn esp32:esp32:esp32 firmware-arduino
arduino-cli monitor -p /dev/ttyUSB0 -c baudrate=115200
```
If the upload hangs on "Connecting...", hold the board's BOOT button.

Expected serial output:
```
IP address: 192.168.x.x
Time synced
[tunnel] connected to relay, sending hello
[tunnel] registered: {"host":"device1.localhost"}
```
Open `https://<name>.onrender.com/` to see the ESP32 page. Body test:
`curl -u user:password -H "Content-Type: text/plain" -d "hello" https://<name>.onrender.com/api/echo`

## Troubleshooting

| Symptom | Cause / fix |
|---|---|
| Relay closes with 4401 / unauthorized | Token in config.h differs from `DEVICES` |
| Browser shows 502 "Tunnel offline" | ESP32 not connected yet; check serial log, relay may be waking up |
| 502 and serial says "local request failed" | Set `LOCAL_HOST` in config.h to the board's Wi-Fi IP |
| 401 in browser | Enter the `VISITOR_AUTH` user and password |
| 413 | Request body over 4 KB (ESP32 buffer limit) |
| 503 "Device busy" | More than 4 simultaneous requests |

## Security notes

- By default the sketch does NOT verify the relay's TLS certificate (it prints a
  warning). Before real use, add `firmware-arduino/root_ca.h` containing
  `static const char ROOT_CA_PEM[] = R"EOF( ...PEM... )EOF";`. It is picked up
  automatically and verification turns on.
- Set `VISITOR_AUTH`, otherwise anyone with the URL can reach your ESP32's web page.
- Never commit `config.h` or real tokens.

## Limits (v1)

HTTP only (no visitor WebSocket upgrades), request bodies up to 4 KB, requests run
one at a time on the ESP32, one relay instance.
