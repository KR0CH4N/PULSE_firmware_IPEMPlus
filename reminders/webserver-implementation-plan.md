# IPEM Plus — ESP32-C5 Web Server & Wi-Fi Provisioning Plan

> **Goal:** Turn the **IPEM Plus (`ESP32-C5`)** into a standalone web server with its own offline Access Point IP (e.g., `192.168.4.1`) for initial setup and local viewing, where users can connect the device to their own router's SSID and password and view a live energy dashboard.
>
> **Related Audit:** See [`firmware-audit-report.md`](firmware-audit-report.md) for the ATM90E36 metering and runtime fixes to pair with this work.

---

## 1. Library Stack (Built-In ESP32 Core — Zero External Dependencies)

All required libraries ship inside the `pioarduino` ESP32-C5 Arduino core already configured in [`platformio.ini`](../platformio.ini):

| Library | Role |
| :--- | :--- |
| `WiFi.h` | Access Point (`WIFI_AP`), Router Station (`WIFI_STA`), and Dual (`WIFI_AP_STA`) modes. |
| `WebServer.h` | Built-in synchronous HTTP server on port `80` (stable on ESP32-C5 with zero third-party compatibility risk). |
| `DNSServer.h` | Captive portal DNS responder in AP mode so phones/laptops auto-open `192.168.4.1`. |
| `Preferences.h` | Persistent ESP32 NVS flash storage for router `ssid` & `password` (survives reboots/power loss). |
| `ESPmDNS.h` | Optional `http://ipem-plus.local` hostname once connected to your router. |

---

## 2. Wi-Fi & Web Server Boot Lifecycle

```text
Power On
  │
  ▼
Load saved SSID + Password from NVS (Preferences namespace: "wifi")
  │
  ├── Credentials found ──► Connect to Router (WIFI_STA, ~15 s timeout)
  │                            ├── Connected ──► Start mDNS (ipem-plus.local) + WebServer (:80)
  │                            └── Failed    ──► Fall back to Offline AP Mode
  │
  └── No credentials    ──► Start Offline AP Mode (WIFI_AP_STA)
                               • Static IP: 192.168.4.1 via WiFi.softAPConfig(...)
                               • Hotspot SSID: IPEM-Plus-XXXX (last 4 MAC hex chars)
                               • Start DNSServer (redirect all DNS → 192.168.4.1)
                               • Start WebServer (:80)
```

* **Why `WIFI_AP_STA` in Offline Mode?** Enabling the station radio alongside the Access Point lets the ESP32-C5 run `WiFi.scanNetworks()` while a phone/PC is connected to `192.168.4.1`, so the Wi-Fi setup form can list nearby routers automatically.
* **Lockout Protection (`User_Button` on `GPIO28`):** Holding `User_Button` (`GPIO28`, `INPUT_PULLUP`) for `5 s` clears saved Wi-Fi credentials from NVS and reboots back into Offline AP mode (`192.168.4.1`).

---

## 3. Planned HTTP Routes (Port `80`)

| Endpoint | Method | Purpose |
| :--- | :--- | :--- |
| `/` | `GET` | Serves the single-page HTML/CSS/JS Dashboard + Wi-Fi Setup UI (stored in flash via `PROGMEM` for single-step upload). |
| `/api/readings` | `GET` | Returns live ATM90E36A values (`voltage`, `current`, `activePower`, `reactivePower`, `apparentPower`, `powerFactor`, `frequency`, `chipTemp`) + Wi-Fi mode/IP/RSSI as JSON. Polled every 1–2 s by the browser. |
| `/api/wifi/scan` | `GET` | Scans nearby 2.4 GHz / 5 GHz routers and returns a JSON array (`ssid`, `rssi`, `secure`). |
| `/api/wifi/connect` | `POST` | Validates and saves submitted `ssid` & `password` to NVS (`Preferences`), returns JSON confirmation, and connects/reboots into router mode. |
| `/api/wifi/reset` | `POST` | Clears saved credentials from NVS and reboots into Offline AP mode (`192.168.4.1`). |
| *(catch-all)* | `onNotFound` | In AP mode, responds with a `302` redirect to `http://192.168.4.1/` so iOS/Android/Windows trigger the captive portal popup. |

---

## 4. Non-Blocking Main Loop Architecture (Required Prerequisite)

`WebServer` needs `server.handleClient()` (and `dnsServer.processNextRequest()` in AP mode) to execute continuously on every loop iteration. All blocking `delay()` calls in [`src/main.cpp`](../src/main.cpp) must be converted to `millis()` timers:

```text
loop()
  ├── [Every iteration]  network.loop()     → server.handleClient(), dnsServer, User_Button check
  ├── [Every 1000 ms]    meter.update()     → read ATM90E36A into MeterData struct, Serial/RS485/OLED
  └── [Optional / timed] statusLed.loop()   → non-blocking RGB / status LED heartbeat (Wi-Fi state color)
```

---

## 5. Target File Structure

| File | Responsibility |
| :--- | :--- |
| `include/Hardware.h` + `src/Hardware.cpp` | Split existing header-only definitions/functions so multi-file builds link cleanly without duplicate symbol errors. |
| `include/ATM90E3x.h` + `src/ATM90E3x.cpp` | ATM90E36A SPI driver (plus accuracy fixes from [`firmware-audit-report.md`](firmware-audit-report.md)). |
| `include/NetworkManager.h` + `src/NetworkManager.cpp` | Wi-Fi AP/STA state machine, NVS (`Preferences`) credential storage, `DNSServer` captive portal, `ESPmDNS`, and `User_Button` reset logic. |
| `include/WebPortal.h` + `src/WebPortal.cpp` | `WebServer` initialization, route registration, and `/api/...` JSON serializers. |
| `include/DashboardHtml.h` | Embedded HTML/CSS/JS dashboard and Wi-Fi provisioning form (`PROGMEM`). |
| `src/main.cpp` | Clean orchestration of `setup()` and non-blocking `millis()` `loop()`. |

---

## 6. Phased Implementation Checklist

### Phase 1 — Non-Blocking Foundation
- [ ] Split [`include/Hardware.h`](../include/Hardware.h) declarations and implementations (`src/Hardware.cpp`) and add `#pragma once` / include guards.
- [ ] Introduce a `MeterData` struct holding the latest ATM90E36A snapshot (decoupled from Serial printing).
- [ ] Replace blocking `delay()` calls in [`src/main.cpp`](../src/main.cpp) (`loop()`) with `millis()` timers.
- [ ] Verify existing USB Serial (`115200`), RS485 (`9600`), LED, and OLED behavior still compiles and runs cleanly.

### Phase 2 — Minimal ESP32-C5 Web Server Bring-Up
- [ ] Implement `NetworkManager` offline Access Point mode (`WIFI_AP_STA`, static IP `192.168.4.1`, `DNSServer` captive portal).
- [ ] Implement `WebPortal` on port `80` with `GET /` (minimal test page) and `GET /api/readings` (live ATM90E36A JSON).
- [ ] Flash and verify from phone/PC: join `IPEM-Plus-XXXX` → browse to `http://192.168.4.1` → confirm live JSON updates without stalling.

### Phase 3 — Router Wi-Fi Provisioning & Fallback
- [ ] Add `Preferences` NVS storage (`ssid`, `password`) and boot-time `WIFI_STA` auto-connect with ~15 s timeout and automatic fallback to AP mode.
- [ ] Add `GET /api/wifi/scan`, `POST /api/wifi/connect`, and `POST /api/wifi/reset`.
- [ ] Add `ESPmDNS` (`http://ipem-plus.local`) when connected to the router.
- [ ] Wire `User_Button` (`GPIO28`, 5-second hold) to clear saved Wi-Fi credentials and return to `192.168.4.1`.
- [ ] Add RGB LED (`GPIO27`) status indication (e.g., Blue = Offline AP, Yellow = Connecting, Green = Connected to Router).

### Phase 4 — Live Dashboard UI & Metering Accuracy Fixes
- [ ] Build the responsive single-page Dashboard UI (`DashboardHtml.h`): live cards for `V1–V3`, `CT1–CT3/CTN`, Active/Reactive/Apparent Power, Power Factor, Frequency, Chip Temp, plus a Wi-Fi Settings tab.
- [ ] Apply the critical ATM90E36 fixes from [`firmware-audit-report.md`](firmware-audit-report.md) (Watts vs. kW deadband, signed phase angle, THD+N `/100`, physical `CT4` `0xD8`, dynamic checksums) so sub-200 W sub-branch loads display accurately on the dashboard.

---

## 7. Open Design Decisions (To Confirm Before Coding)

- [ ] **Offline AP IP & SSID:** Confirm `192.168.4.1` and `IPEM-Plus-XXXX` (and decide: open setup hotspot vs. default password like `ipemplus1234`).
- [ ] **Post-Connect AP Behavior:** Turn off the offline hotspot once connected to the router (recommended, with automatic fallback) vs. keep `AP+STA` always on.
- [ ] **UI Asset Storage:** Embed HTML/CSS/JS in `PROGMEM` (1-step firmware upload) vs. `LittleFS` (separate filesystem image upload).
- [ ] **HTTP Server Choice:** Built-in `WebServer.h` (recommended for ESP32-C5 stability) vs. `ESPAsyncWebServer`.
- [ ] **Optional Settings in Dashboard:** Decide whether to include a Calibration tab (Voltage/Current gains, 50/60 Hz, phase mode saved to NVS) in Phase 4 or defer to a later phase.
