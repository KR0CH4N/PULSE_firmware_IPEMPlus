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

## 2. Wi-Fi & Web Server Boot & Recovery Lifecycle

```text
Power On
  │
  ▼
Call WiFi.persistent(false) & load SSID + Password from NVS (namespace: "wifi")
  │
  ├── Credentials found ──► Connect to Router (WIFI_STA, ~15 s timeout)
  │                            ├── Connected ──► Start mDNS (ipem-plus.local) + WebServer (:80)
  │                            │                 • WiFi.setAutoReconnect(true) for brief drops
  │                            └── Failed    ──► Fall back to Offline AP Mode (WIFI_AP_STA)
  │                                              • Every 2–3 min (when AP has 0 clients),
  │                                                retry STA to recover after router power outages
  │
  └── No credentials    ──► Start Offline AP Mode (WIFI_AP_STA)
                               • Static IP: 192.168.4.1 via WiFi.softAPConfig(...)
                               • Hotspot SSID: IPEM-Plus-XXXX (last 4 MAC hex chars)
                               • Start DNSServer (port 53, redirect all DNS → 192.168.4.1)
                               • Start initial async WiFi.scanNetworks(true)
                               • Start WebServer (:80)
```

* **Why `WIFI_AP_STA` in Offline Mode?** Keeping the station radio enabled alongside the Access Point lets the ESP32-C5 run async `WiFi.scanNetworks(true)` and verify submitted router credentials *before* tearing down the setup hotspot, so the browser can receive either an error message or the newly assigned router IP.
* **Lockout Protection (`User_Button` on `GPIO28`):** Holding `User_Button` (`GPIO28`, `INPUT_PULLUP`) for `5 s` clears saved Wi-Fi credentials from NVS and reboots back into Offline AP mode (`192.168.4.1`) once released (preventing a held pin from interfering with boot).

---

## 3. Planned HTTP Routes (Port `80`)

| Endpoint | Method | Purpose |
| :--- | :--- | :--- |
| `/` | `GET` | Serves the Wi-Fi Setup & Connection Status page (stored in flash via `PROGMEM` for single-step upload). |
| `/api/wifi/status` | `GET` | Returns current mode (`AP` / `CONNECTING` / `STA`), connected SSID, assigned IP, `rssi`, `apSsid`, and `lastError` as JSON. |
| `/api/wifi/scan` | `GET` | Uses async `WiFi.scanNetworks(true)` / `WiFi.scanComplete()`: returns `202` (`{"scanning":true}`) while scanning, or `200` with JSON array (`ssid`, `rssi`, `secure`, `channel`) once ready. |
| `/api/wifi/connect` | `POST` | Validates JSON `ssid` & `password`, schedules a non-blocking STA connection attempt (`requestConnect`), and immediately returns `200` JSON. On success, saves credentials to NVS, starts mDNS, and shuts down AP after a 5–10 s grace period. |
| `/api/wifi/reset` | `POST` | Clears saved credentials from NVS, returns `200` JSON first, then schedules a deferred reboot (`~500 ms`) back into Offline AP mode (`192.168.4.1`). |
| `/favicon.ico` | `GET` | Returns `204 No Content` to avoid wasted redirect loops. |
| OS captive probes | `GET` | Explicit `302` → `http://192.168.4.1/` in AP mode for `/generate_204`, `/hotspot-detect.html`, `/connecttest.txt`, `/ncsi.txt`. |
| *(catch-all)* | `onNotFound` | In AP mode, responds with `302` → `http://192.168.4.1/`; in STA mode, returns `404`. |

> **Notes:** Escape SSID strings safely when building JSON (or use `ArduinoJson`), and require `application/json` on `POST` routes to block simple HTML form CSRF once in STA mode.

---

## 4. Integration Architecture (Keep DitroniX Code Untouched)

To avoid modifying DitroniX's original [`include/Hardware.h`](../include/Hardware.h) or rewriting [`src/main.cpp`](../src/main.cpp)'s `loop()`:

* **Single-include rule:** Only `src/main.cpp` includes `Hardware.h`. Neither `NetworkManager` nor `WebPortal` includes `Hardware.h`—pins (like `User_Button = 28`) are passed via constructor parameters, so there are zero duplicate-symbol linker errors.
* **Background FreeRTOS task:** Spawn a lightweight FreeRTOS task in `setup()` to run `network.loop()` and `portal.loop()` continuously (with `vTaskDelay(pdMS_TO_TICKS(5))`). Because Arduino's `delay()` calls `vTaskDelay()`, the web server stays responsive even while DitroniX's original `loop()` runs unchanged.

```text
FreeRTOS Task (WebServer / Wi-Fi)           DitroniX loop() (unchanged)
  ├── network.loop()  → DNS, STA/AP, reset    └── existing ATM90E36 / Serial / RS485 / OLED
  ├── portal.loop()   → server.handleClient()
  └── vTaskDelay(5 ms)
```

> **Headless note:** If powering the board without a USB Serial monitor attached, either spawn the Wi-Fi task before `while (!Serial);` or add a short timeout to `while (!Serial);` in `setup()`.

---

## 5. Target File Structure

| File | Responsibility |
| :--- | :--- |
| `include/NetworkManager.h` + `src/NetworkManager.cpp` | Non-blocking Wi-Fi AP/STA state machine, async scan wrappers, NVS (`Preferences`) credential storage, `DNSServer` captive portal, `ESPmDNS`, blackout retry, deferred reboot, and `User_Button` reset logic. |
| `include/WebPortal.h` + `src/WebPortal.cpp` | `WebServer` initialization, JSON string escaping, captive portal probe/redirect routes, and `/api/wifi/...` handlers. |
| `include/WifiSetupHtml.h` | Minimal HTML/CSS/JS Wi-Fi setup & connection status page (`PROGMEM`). |
| `src/main.cpp` | Minimal glue in `setup()` to start `NetworkManager`, `WebPortal`, and their background FreeRTOS task (original `Hardware.h` and `loop()` untouched). |

---

## 6. Incremental Implementation Checklist

Execute in strict order—each step compiles and has a concrete verification checkpoint before moving to the next.

### Phase 1 — Offline AP Mode & Web Server Bring-Up
1. - [ ] **Finalize [`include/NetworkManager.h`](../include/NetworkManager.h) for non-blocking operations**
   - Add async scan methods (`startScan()`, `getScanCount()`, `clearScanResults()`, `getScannedNetworkChannel()`), deferred transitions (`requestConnect()`, `requestReboot()`), plus `getApSSID()` and `getLastError()`.
   - Keep zero `#include <Hardware.h>` dependency.
   - *Verify:* Header compiles cleanly when included from `src/main.cpp`.
2. - [ ] **Implement Offline AP + Captive Portal DNS in `src/NetworkManager.cpp`**
   - Call `WiFi.persistent(false)`, generate `IPEM-Plus-XXXX` from MAC, configure `WIFI_AP_STA` + `192.168.4.1`, start `DNSServer` (port `53`), trigger initial `WiFi.scanNetworks(true)`, and drive `dnsServer.processNextRequest()` in `network.loop()`.
   - Start `network` from a FreeRTOS task in `src/main.cpp` (`setup()`).
   - *Verify:* Flash, join `IPEM-Plus-XXXX`, and confirm client gets a `192.168.4.x` IP while DitroniX's existing Serial output continues normally.
3. - [ ] **Create `include/WebPortal.h` + `src/WebPortal.cpp` with status & captive portal routes**
   - Set up `WebServer(80)`, JSON-escape helper, `GET /api/wifi/status`, `GET /favicon.ico` (`204`), OS captive-portal probe routes, and mode-aware `onNotFound` (`302` in AP, `404` in STA).
   - Call `portal.begin()` and `portal.loop()` inside the FreeRTOS task.
   - *Verify:* Join `IPEM-Plus-XXXX`, open `http://192.168.4.1/api/wifi/status`, and confirm valid JSON.
4. - [ ] **Add async `GET /api/wifi/scan`**
   - Wrap `WiFi.scanComplete()` / `WiFi.scanNetworks(true)`: return `202` `{"scanning":true}` while running, or `200` with `[{ssid, rssi, secure, channel}]` when complete (then free scan results).
   - *Verify:* Hit `http://192.168.4.1/api/wifi/scan` and confirm nearby 2.4 GHz / 5 GHz routers appear without dropping the AP connection.
5. - [ ] **Create `include/WifiSetupHtml.h` (`PROGMEM`) and wire `GET /`**
   - Embed a minimal HTML/CSS/JS form (`R"rawliteral(...)rawliteral"`) that fetches `/api/wifi/status`, polls `/api/wifi/scan`, lists clickable routers, and submits SSID/password.
   - *Verify:* Join `IPEM-Plus-XXXX` on phone/PC → captive portal opens `http://192.168.4.1/` and displays status + scanned networks.

### Phase 2 — Router Provisioning, NVS Persistence & Recovery
1. - [ ] **Implement NVS storage (`Preferences`) in `src/NetworkManager.cpp`**
   - Implement `loadCredentials()`, `saveCredentials()`, `clearCredentials()`, `hasSavedCredentials()` under namespace `"wifi"`, validating SSID length (`1–32`) and password length (`0` for open or `8–63`).
   - *Verify:* Credentials persist across a reboot/power cycle.
2. - [ ] **Implement `POST /api/wifi/connect` + non-blocking STA transition**
   - Parse JSON body, call `network.requestConnect(ssid, password)`, and immediately return `200` JSON (never block/reboot in the handler).
   - In `NetworkManager::loop()`, monitor the 15 s connection attempt while keeping AP up: on success, save to NVS, start `ESPmDNS` (`ipem-plus.local`), print router IP to Serial, and shut down AP + DNS after a 5–10 s grace period; on failure, record `lastError` and stay in AP mode.
   - *Verify:* Test a **wrong password** first (UI shows error, AP stays up), then **valid credentials** (UI shows router IP, AP turns off after grace period, `http://<router-ip>/` and `http://ipem-plus.local/` respond on LAN).
3. - [ ] **Implement boot auto-connect & blackout/disconnect recovery**
   - Boot with saved credentials → 15 s `WIFI_STA` attempt → fallback to AP on failure.
   - Enable `WiFi.setAutoReconnect(true)` in STA mode; in fallback AP mode (when credentials exist), retry STA every 2–3 min when `WiFi.softAPgetStationNum() == 0`.
   - *Verify:* Reboot with router on → boots into STA. Reboot with router off → falls back to AP, then reconnects automatically once router returns.
4. - [ ] **Implement credential wipe (`POST /api/wifi/reset` + `User_Button` on `GPIO28`)**
   - `POST /api/wifi/reset`: clear NVS, send `200` JSON first, then call `network.requestReboot(500)`.
   - Poll `User_Button` (`GPIO28`, `LOW` = pressed) in `NetworkManager::loop()`: after 5 s hold, wipe NVS and reboot on button release.
   - *Verify:* Test both web Reset and 5 s button hold → board wipes credentials and returns to `IPEM-Plus-XXXX` (`192.168.4.1`).

---

## 7. Open Design Decisions (To Confirm Before Coding)

- [ ] **Offline AP IP & SSID:** Confirm `192.168.4.1` and `IPEM-Plus-XXXX` — open setup hotspot *(recommended for smooth captive portal UX)* vs. static password.
- [ ] **Post-Connect AP Behavior:** Turn off offline hotspot after a 5–10 s grace period once connected to the router, with automatic fallback + periodic STA retry *(recommended)* vs. keep `AP+STA` always on.
- [ ] **UI Asset Storage:** Embed the setup page in `PROGMEM` *(recommended — 1-step upload)* vs. `LittleFS`.
- [ ] **HTTP Server Choice:** Built-in `WebServer.h` *(recommended for ESP32-C5 stability)* vs. `ESPAsyncWebServer`.
