# IPEM Plus — ESP32-C5 Web Server & Router Wi-Fi Provisioning Plan

> **Scope:** Initialize the **ESP32-C5** as a lightweight web server with its own offline IP address (e.g., `192.168.4.1`) solely for **connecting the IPEM Plus to a user's Wi-Fi router** (SSID/password setup, persistent storage, auto-connect, and safe AP fallback).
>
> **Out of Scope (Separate Implementation):** Live energy dashboard, `/api/readings` telemetry endpoints, and ATM90E36 metering/calibration fixes (tracked separately in [`firmware-audit-report.md`](firmware-audit-report.md)).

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

* **Why `WIFI_AP_STA` in Offline Mode?** Keeping the station radio enabled alongside the Access Point lets the ESP32-C5 run `WiFi.scanNetworks()` while a phone/PC is connected to `192.168.4.1`, so the setup page can display a list of nearby routers.
* **Lockout Protection (`User_Button` on `GPIO28`):** Holding `User_Button` (`GPIO28`, `INPUT_PULLUP`) for `5 s` clears saved Wi-Fi credentials from NVS and reboots back into Offline AP mode (`192.168.4.1`).

---

## 3. Planned HTTP Routes (Port `80`)

| Endpoint | Method | Purpose |
| :--- | :--- | :--- |
| `/` | `GET` | Serves the Wi-Fi Setup & Connection Status page (stored in flash via `PROGMEM` for single-step upload). |
| `/api/wifi/status` | `GET` | Returns current mode (`AP` / `STA`), connected SSID, assigned IP address, and signal strength (`rssi`) as JSON. |
| `/api/wifi/scan` | `GET` | Scans nearby 2.4 GHz / 5 GHz routers and returns a JSON array (`ssid`, `rssi`, `secure`). |
| `/api/wifi/connect` | `POST` | Validates and saves submitted `ssid` & `password` to NVS (`Preferences`), returns JSON confirmation, and connects/reboots into router mode. |
| `/api/wifi/reset` | `POST` | Clears saved credentials from NVS and reboots back into Offline AP mode (`192.168.4.1`). |
| *(catch-all)* | `onNotFound` | In AP mode, responds with a `302` redirect to `http://192.168.4.1/` so iOS/Android/Windows trigger the captive portal popup. |

---

## 4. Non-Blocking Main Loop Architecture (Required Prerequisite)

`WebServer` requires `server.handleClient()` (and `dnsServer.processNextRequest()` in AP mode) to execute continuously on every loop pass. Blocking `delay()` calls in [`src/main.cpp`](../src/main.cpp) must be replaced with `millis()` timers so HTTP requests never stall or time out:

```text
loop()
  ├── [Every iteration]  network.loop()    → server.handleClient(), dnsServer, User_Button check
  ├── [Every 1000 ms]    existing tasks    → ATM90E36A Serial/RS485/OLED printout (unchanged)
  └── [Timed / optional] statusLed.loop()  → non-blocking RGB LED Wi-Fi state indicator
```

---

## 5. Target File Structure

| File | Responsibility |
| :--- | :--- |
| `include/Hardware.h` + `src/Hardware.cpp` | Split existing header-only definitions/functions so multi-file builds link cleanly without duplicate symbol errors. |
| `include/NetworkManager.h` + `src/NetworkManager.cpp` | Wi-Fi AP/STA state machine, NVS (`Preferences`) credential storage, `DNSServer` captive portal, `ESPmDNS`, and `User_Button` reset logic. |
| `include/WebPortal.h` + `src/WebPortal.cpp` | `WebServer` initialization, captive portal redirect, and `/api/wifi/...` handlers. |
| `include/WifiSetupHtml.h` | Minimal HTML/CSS/JS Wi-Fi setup & connection status page (`PROGMEM`). |
| `src/main.cpp` | Clean `setup()` and non-blocking `millis()` `loop()`. |

---

## 6. Phased Implementation Checklist

### Phase 1 — Non-Blocking Foundation
- [ ] Split [`include/Hardware.h`](../include/Hardware.h) declarations and implementations (`src/Hardware.cpp`) and add `#pragma once` / include guards.
- [ ] Replace blocking `delay()` calls in [`src/main.cpp`](../src/main.cpp) (`loop()`) with `millis()` timers.
- [ ] Verify existing USB Serial (`115200`), RS485 (`9600`), LED, and OLED behavior still compiles and runs cleanly.

### Phase 2 — Offline AP Web Server Bring-Up
- [ ] Implement `NetworkManager` offline Access Point mode (`WIFI_AP_STA`, static IP `192.168.4.1`, `DNSServer` captive portal).
- [ ] Implement `WebPortal` on port `80` with `GET /` (Wi-Fi setup page), `GET /api/wifi/status`, and `GET /api/wifi/scan`.
- [ ] Flash and verify from phone/PC: join `IPEM-Plus-XXXX` → open `http://192.168.4.1` (or captive portal popup) → confirm nearby Wi-Fi networks appear in the scan list.

### Phase 3 — Router Connection, NVS Persistence & Recovery
- [ ] Add `Preferences` NVS storage (`ssid`, `password`) and `POST /api/wifi/connect` + `POST /api/wifi/reset`.
- [ ] Implement boot-time `WIFI_STA` auto-connect (~15 s timeout) with automatic fallback to Offline AP mode if the router is unreachable or credentials fail.
- [ ] Add `ESPmDNS` (`http://ipem-plus.local`) once connected to the router and print the router-assigned IP to USB Serial.
- [ ] Wire `User_Button` (`GPIO28`, 5-second hold) to wipe saved Wi-Fi credentials and reboot into `192.168.4.1`.
- [ ] Add RGB LED (`GPIO27`) Wi-Fi status feedback (e.g., Blue = Offline AP, Yellow = Connecting, Green = Connected to Router).

---

## 7. Open Design Decisions (To Confirm Before Coding)

- [ ] **Offline AP IP & SSID:** Confirm `192.168.4.1` and `IPEM-Plus-XXXX` (and decide: open setup hotspot vs. default password like `ipemplus1234`).
- [ ] **Post-Connect AP Behavior:** Turn off the offline hotspot once connected to the router (recommended, with automatic fallback) vs. keep `AP+STA` always on.
- [ ] **UI Asset Storage:** Embed the setup page in `PROGMEM` (1-step firmware upload, ideal for a lightweight Wi-Fi form) vs. `LittleFS`.
- [ ] **HTTP Server Choice:** Built-in `WebServer.h` (recommended for ESP32-C5 stability) vs. `ESPAsyncWebServer`.
