# IPEM Plus — ESP32-C5 Web Server & Router Wi-Fi Provisioning Plan

> **Scope:** Initialize the **ESP32-C5** as a lightweight web server with its own offline IP address solely for **connecting the IPEM Plus to a user's Wi-Fi router** (SSID/password setup, persistent storage, auto-connect, and safe AP fallback).
>
> **Out of Scope (Separate Implementation):** Live energy dashboard, `/api/readings` telemetry endpoints, and ATM90E36 metering/calibration fixes (tracked separately in [`firmware-audit-report.md`](firmware-audit-report.md)).

---

## 0. Build Prerequisite (Blocking)

`pio run` currently fails before compiling anything. The `esp32-arduino-libs` package cannot unpack because its nested `connectedhomeip` paths exceed the Windows 260-character `MAX_PATH` limit:

```
FileNotFoundError: [Errno 2] No such file or directory:
'C:\Users\bacul\.platformio\.cache\tmp\pkg-installing-...\esp32-arduino-libs\esp32c3\include\
espressif__esp_matter\connectedhomeip\connectedhomeip\src\app\clusters\
camera-av-settings-user-level-management-server\CameraAvSettingsUserLevelManagementCluster.h'
```

This is an environment problem, not a code problem, and **no verification checkpoint in this plan can be run until it is fixed.** Shorten the PlatformIO core path in [`platformio.ini`](../platformio.ini):

```ini
[platformio]
core_dir = C:/.pio
```

Alternatively enable `LongPathsEnabled` under `HKLM:\SYSTEM\CurrentControlSet\Control\FileSystem` and reboot. `core_dir` is the less invasive fix.

---

## 1. Library Stack (Built-In ESP32 Core — Zero External Dependencies)

All required libraries ship inside the `pioarduino` ESP32-C5 Arduino core already configured in [`platformio.ini`](../platformio.ini):

| Library | Role |
| :--- | :--- |
| `WiFi.h` | Access Point (`WIFI_AP`), Router Station (`WIFI_STA`), and Dual (`WIFI_AP_STA`) modes. |
| `WebServer.h` | Built-in synchronous HTTP server on port `80` (stable on ESP32-C5 with zero third-party compatibility risk). |
| `DNSServer.h` | Captive portal DNS responder in AP mode so phones/laptops auto-open the setup page. |
| `Preferences.h` | Persistent ESP32 NVS flash storage for router `ssid` & `password` (survives reboots/power loss). |
| `ESPmDNS.h` | Optional `http://ipem-plus.local` hostname once connected to your router. |

---

## 2. Implementation Conventions (Apply Everywhere)

These are repeated at the top of [`src/NetworkManager.cpp`](../src/NetworkManager.cpp) and must hold in `WifiWebServer` too.

### 2.1 Rollover-safe timing

Five separate deadlines exist in this design (deferred reboot, reset-button hold, connect timeout, AP grace period, blackout retry interval). All of them compare **elapsed** time, never absolute timestamps:

```cpp
if (millis() - startMs >= durationMs)   // correct
if (millis() > deadlineMs)              // WRONG — breaks after ~49.7 days
```

`millis()` is `uint32_t` and wraps after 49.7 days. A mains energy monitor is expected to run far longer than that, so the wrong form eventually stalls whichever timer uses it.

### 2.2 Error reporting

Every failed operation records a short, user-displayable reason; `Serial.println()` alone is not enough because the user holding a phone never sees Serial. The current API has one `lastError` string, so successful operations must not erase another operation's still-relevant error. If the UI needs to report connection and scan errors independently, add separate error fields or an error category rather than letting frequent scan polling overwrite the connection result.

### 2.3 Single-task ownership

`NetworkManager` has no internal locking. **All** `NetworkManager` and `WifiWebServer` calls must happen inside the one FreeRTOS network task. `getStatus()` and `getApSSID()` return `String` by value; calling them from the Arduino loop task can tear the heap buffer.

### 2.4 One source of truth for the AP address

The selected setup IP is **`192.168.5.1`**. `startAccessPoint()` is the only place that configures it. The DNS responder and every captive-portal redirect must read `WiFi.softAPIP()` (exposed to `WifiWebServer` through `getApIP()`); do not duplicate the literal elsewhere.

### 2.5 Async scan return values are counter-intuitive

For `WiFi.scanNetworks(true, showHidden)`, `WIFI_SCAN_RUNNING` (`-1`) means the asynchronous request was accepted; `WIFI_SCAN_FAILED` (`-2`) means it could not be started. `WiFi.scanComplete()` has different meaning: `-1` means still running, a value `>= 0` is the completed result count (including zero), and `-2` means no result is currently available, such as before a scan or after a timeout. On `scanComplete() == -2`, the route should start or retry an asynchronous scan and answer `202`, with retry backoff if starts keep failing. Writing `return WiFi.scanNetworks(...) >= 0;` is always `false` on async acceptance.

---

## 3. Wi-Fi & Web Server Boot & Recovery Lifecycle

```text
Power On
  │
  ▼
pinMode(User_Button, INPUT_PULLUP)
Call WiFi.persistent(false) & load SSID + Password from NVS (namespace: "wifi")
  │
  ├── Credentials found ──► Connect to Router (WIFI_STA, ~15 s timeout)
  │                            ├── Connected ──► Start mDNS (ipem-plus.local) + WebServer (:80)
  │                            │                 • WiFi.setAutoReconnect(true) for brief drops
  │                            │                 • MDNS.addService("http","tcp",80)
  │                            └── Failed    ──► Fall back to Offline AP Mode (WIFI_AP_STA)
  │                                              • Every 2–3 min (when AP has 0 clients),
  │                                                retry STA to recover after router power outages
  │
  └── No credentials    ──► Start Offline AP Mode (WIFI_AP_STA)
                               • Static IP via WiFi.softAPConfig(...)  [see §8]
                               • Hotspot SSID: IPEM-Plus-XXXX (last 4 MAC hex chars)
                               • Start DNSServer (port 53, redirect all DNS → WiFi.softAPIP())
                               • Start initial async WiFi.scanNetworks(true)
                               • Start WebServer (:80)
```

* **Why `WIFI_AP_STA` in Offline Mode?** Keeping the station radio enabled alongside the Access Point lets the ESP32-C5 run async `WiFi.scanNetworks(true)` and verify submitted router credentials *before* tearing down the setup hotspot, so the browser can receive either an error message or the newly assigned router IP.
* **Dual-band caveat:** AP and STA share one radio and must share a channel. A scan that sweeps 5 GHz while the AP sits on 2.4 GHz can briefly stutter joined clients, and takes noticeably longer than a single-band scan. Expect this during Phase 1 step 4; it is not a bug.
* **Lockout Protection (`User_Button` on `GPIO28`):** Holding `User_Button` (`GPIO28`, `INPUT_PULLUP`) for `5 s` clears saved Wi-Fi credentials from NVS and reboots back into Offline AP mode **once released** (a pin still held through the reboot would otherwise re-trigger the wipe on the next boot, in a loop).
* **Credentials are never saved before they are proven.** `requestConnect()` stores them in RAM only; `loop()` writes them to NVS after `WL_CONNECTED`. Saving first would persist a mistyped password and make the next boot fail into AP mode with no indication why.

---

## 4. Planned HTTP Routes (Port `80`)

| Endpoint | Method | Purpose |
| :--- | :--- | :--- |
| `/` | `GET` | Serves the Wi-Fi Setup & Connection Status page (stored in flash via `PROGMEM` for single-step upload). |
| `/api/wifi/status/` | `GET` | Returns current mode (`AP` / `CONNECTING` / `STA`), connected SSID, assigned IP, `rssi`, `apSsid`, and `lastError` as JSON. Mode must be reconciled against the driver, not read from the cached member — see §5. |
| `/api/wifi/scan/` | `GET` | Uses async `WiFi.scanNetworks(true)` / `WiFi.scanComplete()`: returns `202` (`{"scanning":true}`) while `getScanCount()` is `-1`, or `200` with JSON array (`ssid`, `rssi`, `secure`, `channel`) once it is `>= 0`. Calls `clearScanResults()` after serialising. |
| `/api/wifi/connect/` | `POST` | Validates JSON `ssid` & `password`, schedules a non-blocking STA connection attempt (`requestConnect`), and immediately returns `200` JSON. Rejected with `409` if an attempt is already in flight. |
| `/api/wifi/reset/` | `POST` | Clears saved credentials from NVS, returns `200` JSON first, then schedules a deferred reboot (`~500 ms`) back into Offline AP mode. |
| `/favicon.ico` | `GET` | Returns `204 No Content` to avoid wasted redirect loops. |
| OS captive probes | `GET` | Explicit `302` → `http://` + `getApIP()` in AP mode for `/generate_204`, `/hotspot-detect.html`, `/connecttest.txt`, `/ncsi.txt`. |
| *(catch-all)* | `onNotFound` | In AP mode, responds with `302` → `http://` + `getApIP()`; in STA mode, returns `404`. |

> **Notes:**
> * Escape SSID strings and `lastError` safely when building JSON (or use `ArduinoJson`). Keep recorded error text free of quotes and backslashes to begin with.
> * Require `application/json` on `POST` routes to block simple HTML form CSRF once in STA mode.
> * Redirect targets read `getApIP()`; no route hardcodes an address (§2.4).

---

## 5. `NetworkManager` API Corrections Required Before `WifiWebServer`

`WifiWebServer` consumes these directly, so settle them first or the gaps get hardcoded into route handlers:

| Item | Problem | Fix |
| :--- | :--- | :--- |
| `stopCaptivePortal()` | Definition and declaration return types differed. | Fixed: definition is now `void`. |
| `startScan()` | `begin()` calls it and its asynchronous implementation now exists. | Implemented; verify it with the firmware build. |
| `startCaptivePortal()` | `bool` return with an empty body; `begin()` branches on an undefined return value. | Implemented: wildcard DNS starts at the active AP address and reports failure. |
| `getScannedNetworkEncryption()` | A `bool` return could not distinguish an invalid index from an open network. | Implemented as `int8_t`: `-1` invalid, `0` open, `1` secure. |
| `getScannedNetwork*()` ×4 | Getters are `const`; they should not mutate `lastError`. | Implemented with bounds checks and documented sentinels; callers still check scan state. |
| `getStatus()` | Ambiguous in `AP_STA`, where two interfaces are up with two IPs. `mode` also drifts from the driver during auto-reconnect. | Implemented: derive reported mode from connection intent and active driver interfaces; return station details when connected, otherwise AP details when active. |
| `getApIP()` | `WifiWebServer` needs the AP address while in STA mode to build captive redirects; the status snapshot cannot carry both. | Implemented: returns `WiFi.softAPIP()`. |
| `connectToRouter()`, `scanNetworks()` | Blocking connection helper should not be callable from a handler; synchronous scan API has no caller and duplicates async scanning. | `connectToRouter()` is private and used only during boot; the unused `scanNetworks()` API was removed. |
| `Preferences` member | Held for the object's lifetime while every credential guide says open/close per transaction. | Removed from the header; `NetworkManager.cpp` includes `Preferences` and opens a local object per transaction. |
| Private state | Error, pending-connect, reboot, AP-grace, and retry fields are now present in the header; a separate scan flag was intentionally omitted because the Wi-Fi driver reports scan state. | Verify the declared state against the implementation as methods are completed. |
| Copy semantics | Owns a `DNSServer` and mutable Wi-Fi state. | Copy constructor and copy assignment are `= delete`. |

---

## 6. Integration Architecture (Keep DitroniX Code Untouched)

To avoid modifying DitroniX's original [`include/Hardware.h`](../include/Hardware.h) or rewriting [`src/main.cpp`](../src/main.cpp)'s `loop()`:

* **Single-include rule:** Only `src/main.cpp` includes `Hardware.h`. Neither `NetworkManager` nor `WifiWebServer` includes it — pins (like `User_Button = 28`) are passed via constructor parameters, so there are zero duplicate-symbol linker errors. Drop the constructor's `= 28` default and pass `User_Button` explicitly; the default re-hardcodes the very number this rule exists to avoid.
* **`NetworkManager::begin()` owns its own `pinMode`.** The network task starts before `ConfigureBoard()` runs, so the reset pin would otherwise float for the first seconds of boot and could self-trigger a credential wipe.
* **Background FreeRTOS task:** A task in `setup()` now runs `network.loop()` continuously. When `WifiWebServer` is added, its `begin()` and `loop()` must run in this same task. Because Arduino's `delay()` calls `vTaskDelay()`, the web server can stay responsive while DitroniX's original `loop()` runs unchanged.

```text
FreeRTOS Task (Wi-Fi; WebServer when added)  DitroniX loop() (unchanged)
  ├── network.loop()  → DNS, STA/AP, reset    └── existing ATM90E36 / Serial / RS485 / OLED
  ├── wifiWebServer.loop() → server.handleClient() (to be added with WifiWebServer)
  └── vTaskDelay(5 ms)
```

**Task parameters — do not leave these to defaults:**

| Parameter | Value | Why |
| :--- | :--- | :--- |
| Stack | `8192` bytes | Wi-Fi init, `DNSServer`, `WebServer` and `String` JSON building overflow the small defaults, and the panic looks like an unrelated crash. |
| Priority | `1` | Above idle, below the Wi-Fi driver. |
| `begin()` failure | Log `lastError`, retry after 5 seconds | Do not fall through to `loop()` on a manager whose AP never came up. |
| Tick delay | 5 ms, with a minimum of one FreeRTOS tick | Avoids a zero-tick delay if `pdMS_TO_TICKS(5)` rounds down on a slower tick rate. |

> **Headless note:** Spawn the Wi-Fi task *before* `while (!Serial);` in `setup()`, or add a timeout to that wait, so a board powered without a USB serial monitor still brings up Wi-Fi.

---

## 7. Target File Structure

| File | Responsibility |
| :--- | :--- |
| `include/NetworkManager.h` + `src/NetworkManager.cpp` | Non-blocking Wi-Fi AP/STA state machine, async scan wrappers, NVS (`Preferences`) credential storage, `DNSServer` captive portal, `ESPmDNS`, blackout retry, deferred reboot, and `User_Button` reset logic. |
| `include/WifiWebServer.h` + `src/WifiWebServer.cpp` | `WebServer` initialization, JSON string escaping, captive portal probe/redirect routes, and `/api/wifi/...` handlers. |
| `include/APSetupFrontend.h` | Minimal HTML/CSS/JS Wi-Fi setup & connection status page (`PROGMEM`). |
| `src/main.cpp` | Starts `NetworkManager` in a background FreeRTOS task; add `WifiWebServer` to that task when implemented (original `Hardware.h` and `loop()` untouched). |

---

## 8. Open Design Decisions (To Confirm Before Coding)

- [x] **Offline AP IP:** Use `192.168.5.1`. `startAccessPoint()` configures it; DNS and redirects must read `WiFi.softAPIP()` (§2.4).
- [ ] **Setup SSID:** Confirm `IPEM-Plus-XXXX` — open setup hotspot *(recommended for smooth captive portal UX)* vs. static password. If open, delete the unused `apPassword` member.
- [ ] **MAC source for the SSID suffix:** `WiFi.macAddress()` (station, current) vs. `WiFi.softAPmacAddress()`. They differ, so the suffix will not match the AP MAC a user sees in a Wi-Fi scanner. Only matters if the board gets a printed label.
- [ ] **Post-Connect AP Behavior:** Turn off offline hotspot after a 5–10 s grace period once connected to the router, with automatic fallback + periodic STA retry *(recommended)* vs. keep `AP+STA` always on.
- [ ] **UI Asset Storage:** Embed the setup page in `PROGMEM` *(recommended — 1-step upload)* vs. `LittleFS`.
- [ ] **HTTP Server Choice:** Built-in `WebServer.h` *(recommended for ESP32-C5 stability)* vs. `ESPAsyncWebServer`.

---

## 9. Incremental Implementation Checklist

Execute in strict order—each step compiles and has a concrete verification checkpoint before moving to the next.

### Phase 0 — Unblock the Build
1. - [ ] **Fix the `MAX_PATH` install failure** (§0) by setting `core_dir`.
   - *Verify:* `pio run -e esp32c5` completes the toolchain install and reaches compilation.

### Phase 1 — Offline AP Mode & Web Server Bring-Up
1. - [ ] **Finalize [`include/NetworkManager.h`](../include/NetworkManager.h)**
   - Public API: async scan methods (`startScan()`, `getScanCount()`, `clearScanResults()`, `getScannedNetworkChannel()`), deferred transitions (`requestConnect()`, `requestReboot()`), plus `getApSSID()`, `getApIP()` and `getLastError()`.
   - **Private state** — `lastError`; pending-connect fields; reboot/grace/retry timers are declared and match the implementation. No separate scan flag is needed when the Wi-Fi driver is the source of scan state.
   - Implemented: removed the `Preferences` member/include and constructor's `= 28` default; copy construction and assignment are deleted. Kept `apPassword` pending the setup-AP security decision. The blocking boot helper is private; the unused synchronous scan API was removed.
   - *Build verification pending:* compile the header with `src/main.cpp` once PlatformIO is available.
   - Keep zero `#include <Hardware.h>` dependency.
   - *Verify:* Header compiles cleanly when included from `src/main.cpp`.
2. - [ ] **Implement Offline AP + Captive Portal DNS in `src/NetworkManager.cpp`**
   - Implemented: corrected the `NetworkManager.h` include; AP startup; captive DNS start/stop; asynchronous scanning and result getters.
   - `begin()` configures the reset pin, tries saved credentials for the configured timeout, falls back to AP on failure, tolerates captive-DNS failure, and requests an asynchronous scan in AP mode.
   - `loop()` now handles deferred reboot, reset-button credential clearing, DNS pumping, queued connection start/monitoring, debounced AP recovery after station loss, and blackout retry. It waits for active scans before starting a queued connection. Blackout checks are rate-limited even when no credentials are saved. AP grace-period shutdown remains pending.
   - Implemented: `src/main.cpp` starts `NetworkManager` in a FreeRTOS task from `setup()` with the §6 stack and priority; the task retries failed startup and services `network.loop()`. Add `WifiWebServer` calls to this same task when the server is implemented.
   - Implemented portions (reviewed in `src/NetworkManager.cpp`):
     - [x] `NetworkManager` constructor stores the reset-button pin and leaves hardware startup to `begin()`.
     - [x] `begin()` configures the reset pin, tries saved credentials first, and starts the AP/DNS/scan fallback when appropriate.
     - [x] `startAccessPoint()` configures the AP address, derives its SSID from the AP MAC, and records startup errors.
     - [x] `startCaptivePortal()` starts wildcard DNS at the active AP address; `stopCaptivePortal()` is safe when DNS is not running.
     - [x] `startScan()` avoids connection attempts, handles an already-running scan, and otherwise starts asynchronously.
     - [x] `clearScanResults()` releases completed scan results; callers must not invoke it during a live scan.
     - [x] `getScanCount()` reports the driver scan status, and `getScannedNetworkSSID()` validates availability and index bounds.
     - [x] `getScannedNetworkRSSI()`, `getScannedNetworkEncryption()`, and `getScannedNetworkChannel()` validate indexes and return their documented sentinel values.
     - [x] `getStatus()`, `getApIP()`, `getLastError()`, `getApSSID()`, `isConnected()`, and `isAccessPointActive()` provide status snapshots and driver-backed accessors.
     - [x] `loop()` processes captive DNS, deferred reboot, reset-button requests, connection attempts, station-loss AP recovery, and blackout retries. AP grace-period shutdown remains pending.
     - [x] Reset flow: `resetButtonRequested()` detects a qualifying hold on release; `clearCredentials()` wipes NVS; `requestReboot()` defers restart; `loop()` services the timer and reset request.
     - [x] `hasSavedCredentials()` and boot auto-connect in `begin()` try stored credentials before AP fallback.
     - [x] `loop()` checks saved credentials at most every three minutes in AP mode and retries only when no AP clients are connected; station-only loss is debounced for 30 seconds before AP recovery.
   - *Verify:* Flash, join `IPEM-Plus-XXXX`, and confirm the client gets an address on the AP subnet while DitroniX's existing Serial output continues normally.
3. - [ ] **Create `include/WifiWebServer.h` + `src/WifiWebServer.cpp` with status & captive portal routes**
   - Set up `WebServer(80)`, JSON-escape helper, `GET /api/wifi/status/`, `GET /favicon.ico` (`204`), OS captive-portal probe routes, and mode-aware `onNotFound` (`302` in AP, `404` in STA). All redirects read `getApIP()`.
   - Call `wifiWebServer.begin()` and `wifiWebServer.loop()` inside the FreeRTOS task — never from the Arduino loop (§2.3).
   - Lifecycle scaffold implemented: `begin()` registers `/`, status, scan, and not-found handlers and starts the server; `loop()` calls `handleClient()`. Unimplemented page/status/scan handlers currently return explicit placeholder responses.
   - *Verify:* Join `IPEM-Plus-XXXX`, open `/api/wifi/status/` on the AP address, and confirm valid JSON.
4. - [ ] **Add async `GET /api/wifi/scan/`**
   - Wrap `getScanCount()`: return `202` `{"scanning":true}` on `-1`; return `200` with `[{ssid, rssi, secure, channel}]` on `>= 0`, then call `clearScanResults()`. On `-2`, start or retry an async scan and return `202`; rate-limit retries if scan starts repeatedly fail.
   - *Verify:* Hit the scan route and confirm nearby 2.4 GHz / 5 GHz routers appear without dropping the AP connection. A brief stutter is expected (§3).
5. - [ ] **Create `include/APSetupFrontend.h` (`PROGMEM`) and wire `GET /`**
   - Embed a minimal HTML/CSS/JS form (`R"rawliteral(...)rawliteral"`) that fetches `/api/wifi/status/`, polls `/api/wifi/scan/`, lists clickable routers, and submits SSID/password.
   - *Verify:* Join `IPEM-Plus-XXXX` on phone/PC → captive portal opens the setup page and displays status + scanned networks.

### Phase 2 — Router Provisioning, NVS Persistence & Recovery
1. - [ ] **Implement NVS storage (`Preferences`) in `src/NetworkManager.cpp`**
   - Implemented: shared credential validation plus `loadCredentials()`, `saveCredentials()`, `clearCredentials()`, and `hasSavedCredentials()` using local `Preferences` under namespace `"wifi"`. Credential validation uses SSID length (`1–32`) and password length (`0` for open or `8–63`); writes are checked.
   - *Verify:* Credentials persist across a reboot/power cycle.
2. - [ ] **Implement `POST /api/wifi/connect/` + non-blocking STA transition**
   - Parse JSON body, call `network.requestConnect(ssid, password)`, and immediately return `200` JSON (never block or reboot in the handler). If it returns false, inspect `getStatus().mode`: return `409` for `Connecting` and a validation error otherwise. This preserves the active attempt's error.
   - Implemented in `NetworkManager`: `requestConnect()` validates and queues a nonblocking request; `loop()` clears stale connection errors when an attempt starts, waits for a prior station disconnect before accepting success, monitors terminal failures/timeouts, saves credentials after connecting to the requested SSID, and keeps or restores the AP on failure.
   - Still add the HTTP route and finish the successful-connection path: start `ESPmDNS` (`ipem-plus.local`) with `addService("http","tcp",80)`, print the router IP, and shut down AP + DNS after the grace period.
   - *Verify:* Test a **wrong password** first (UI shows the error, AP stays up, nothing was written to NVS), then **valid credentials** (UI shows router IP, AP turns off after the grace period, `http://<router-ip>/` and `http://ipem-plus.local/` respond on LAN).
3. - [ ] **Implement boot auto-connect & blackout/disconnect recovery**
   - Implemented: `begin()` attempts saved credentials for the supplied timeout, enables auto-reconnect on success, and falls back to AP if the attempt fails. In AP mode, `loop()` checks saved credentials at most every three minutes and retries only with no AP clients. In STA-only mode, it waits 30 seconds of continuous loss before restoring the AP and captive DNS.
   - Still implement mDNS startup/restart after a successful connection and test boot/recovery behavior on-device.
   - *Verify:* Reboot with router on → boots into STA. Reboot with router off → falls back to AP, then reconnects automatically once the router returns. Confirm `ipem-plus.local` resolves after recovery.
4. - [ ] **Implement credential wipe (`POST /api/wifi/reset/` + `User_Button` on `GPIO28`)**
   - Implemented in `NetworkManager`: `clearCredentials()`, `clearCredentialsAndReboot()`, and active-low `resetButtonRequested()` which reports a 5 s hold on release; `loop()` clears credentials and schedules a deferred reboot.
   - Still add `POST /api/wifi/reset/`: clear NVS, send `200` JSON first, then schedule `network.requestReboot(500)`.
   - *Verify:* Test both web Reset and the 5 s button hold → board wipes credentials and returns to `IPEM-Plus-XXXX`. Hold the button down through the reboot and confirm it does **not** wipe a second time.
