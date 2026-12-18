
#include <Arduino.h>    // Provides Arduino types such as String, IPAddress, and fixed-width integer types.
#include <DNSServer.h>  // Provides the DNS server used to redirect captive-portal requests.
#include <Preferences.h> // Provides access to ESP32 non-volatile storage for saved Wi-Fi credentials.
#include <WiFi.h>       // Provides Wi-Fi interfaces and types used by the network manager.

#include <"NetworkManager.h">

// ============================================================================
// FILE-WIDE IMPLEMENTATION CONVENTIONS
// These apply to every method below and are stated once here instead of being
// repeated in each guide.
// ============================================================================
//
// TIMING: compare elapsed time, never absolute timestamps.
//   Correct: if (millis() - startMs >= durationMs)
//   Wrong:   if (millis() > deadlineMs)
//   millis() is uint32_t and wraps after ~49.7 days. This board is designed to
//   run for months, so the wrong form will eventually stall a deferred reboot,
//   a reset hold, a connect timeout, an AP grace period, or a blackout retry.
//
// ERRORS: every failure records a short, user-displayable reason in lastError;
//   Serial.println() alone is not enough. A successful operation clears only
//   the error it owns. Since lastError is a single shared string, keep scan
//   failures from overwriting or clearing connection failures; use separate
//   error fields if the UI needs to display both categories independently.
//
// THREADING: this class has no internal locking. Every method must be called
//   from the single FreeRTOS network task created in main.cpp. getStatus() and
//   getApSSID() return String by value; calling them from another task can tear
//   the heap-allocated buffer.
//
// AP ADDRESS: never hardcode the setup IP outside startAccessPoint(). Every
//   other method, and all of WebPortal, reads it from WiFi.softAPIP() so the DNS
//   answer and the HTTP redirects cannot drift from the configured address.
//
// ============================================================================
// PRIVATE STATE - now declared in NetworkManager.h
// The guides below reference these fields. All are present as of the startScan()
// implementation; the list is kept here as a map of what each one is for.
// ============================================================================
//   String   lastError;                // Most recent user-displayable failure.
//   String   pendingSSID;              // SSID awaiting a connection attempt.
//   String   pendingPassword;          // Password awaiting a connection attempt.
//   uint32_t pendingTimeoutMs = 0;     // Timeout allowed for the pending attempt.
//   uint32_t connectStartMs = 0;       // millis() when the attempt began.
//   bool     connectPending = false;   // A requestConnect() awaits loop().
//   uint32_t rebootArmedMs = 0;        // millis() when the reboot was armed.
//   uint32_t rebootDelayMs = 0;        // Delay to wait before ESP.restart().
//   bool     rebootArmed = false;      // Whether a deferred reboot is scheduled.
//   uint32_t apShutdownArmedMs = 0;    // millis() when the grace period began.
//   bool     apShutdownArmed = false;  // Whether the AP is due to shut down.
//   uint32_t lastRetryMs = 0;          // millis() of the last blackout retry.
// Deliberately absent: a scanInFlight flag. WiFi.scanComplete() already reports
// running / complete / none from the driver, and a cached copy can only lag it.
//
// ============================================================================
// PENDING HEADER CHANGES - apply these before implementing the dependent methods
// ============================================================================
//   1. getScannedNetworkEncryption() returns bool, which cannot distinguish an
//      invalid index from an open network. Widen it to int8_t (-1 invalid,
//      0 open, 1 secure), or require callers to validate indexes first.
//   2. Add getApIP() so WebPortal can obtain WiFi.softAPIP() without duplicating
//      the address configured by startAccessPoint().
//   3. Keep the four const scan getters side-effect-free and use documented
//      sentinel values for invalid indexes; they should not write lastError.
//   4. Make connectToRouter() and scanNetworks() private. Both block for
//      seconds and would stall the web server if called from a route handler.
//   5. Remove the Preferences member. It is meant to be opened and closed around
//      each transaction; a long-lived handle hides its open/closed state and is
//      easy to desync around a deferred reboot. Use a local Preferences inside
//      each of the four credential methods instead.
//   6. Delete apPassword unless a password-protected setup AP is chosen.
//   7. Delete the copy constructor and copy assignment. This class owns a
//      DNSServer and an NVS handle and must not be copied.
// ============================================================================

// Constructor - IMPLEMENTED. Stores the reset pin; hardware setup remains in begin().
NetworkManager::NetworkManager(uint8_t resetButtonPin)
    : resetButtonPin(resetButtonPin) // Store the reset button pin; other members keep their defaults.
{ // Open constructor body.
} // Close constructor body without hardware calls.

// Phase 1 AP-only startup - IMPLEMENTED. STA auto-connect remains for Phase 2.
bool NetworkManager::begin(uint32_t stationTimeoutMs) // Initialize network hardware and startup state.
{
    pinMode(resetButtonPin, INPUT_PULLUP); // Pull the reset pin up before any task polls it.
    (void)stationTimeoutMs; // Silence unused warning until Phase 2 STA timeout is added.

    WiFi.persistent(false); // Stop the Wi-Fi stack from auto-saving credentials to flash.

    if (!startAccessPoint()) // Attempt to bring up the offline setup access point.
    {
        Serial.println("NetworkManager: failed to start access point"); // Log AP startup failure to serial.
        return false; // Abort startup because the device has no active AP.
    }

    if (!startCaptivePortal()) // Attempt to start wildcard DNS for captive-portal redirects.
    {
        lastError = "Failed to start captive portal DNS"; // Record the DNS failure for error reporting.
        Serial.println("NetworkManager: failed to start captive portal DNS"); // Log DNS failure while keeping AP up.
    }
    
    if (!startScan(true)) // Kick off an asynchronous Wi-Fi scan without blocking.
    {
        Serial.println("NetworkManager: initial Wi-Fi scan did not start"); // Log scan warning without failing boot.
    }

    return true; // Report startup success with the AP running.
}


// Guide for implementing NetworkManager::loop():
// Run each step on every pass without waiting for Wi-Fi or DNS operations.
//
// 1. DEFERRED REBOOT. If rebootArmed and millis() - rebootArmedMs >=
//    rebootDelayMs, call ESP.restart() and return.
//
// 2. CAPTIVE DNS. If captivePortalStarted, call
//    dnsServer.processNextRequest() once; do not drain requests in a loop.
//
// 3. RESET BUTTON. Poll resetButtonRequested(). When it reports a qualifying
//    release, clear credentials and schedule requestReboot(). If clearing fails,
//    keep the error and do not reboot.
//
// 4. START A QUEUED CONNECTION. If connectPending is true, call WiFi.begin()
//    with pendingSSID and pendingPassword, set connectStartMs = millis(), and
//    clear connectPending. Do not wait for the connection to finish.
//
// 5. MONITOR THE CONNECTION. While mode == Connecting, check WiFi.status():
//      - WL_CONNECTED: save the proven credentials; enable auto-reconnect;
//        attempt mDNS; set mode = Station; arm the AP grace timer. A storage or
//        mDNS failure must be reported without pretending Wi-Fi failed.
//      - Timeout or terminal failure: record a user-facing error, clear pending
//        connection data, return to AccessPoint mode, and keep AP/DNS available.
//    Compare elapsed time using millis() - connectStartMs.
//
// 6. AP GRACE PERIOD. If the grace period elapsed and the station is still
//    connected, stop captive DNS, shut down the AP, switch to WIFI_STA, and
//    disarm the timer. If the station disconnected before shutdown, disarm the
//    timer and keep the AP available.
//
// 7. RECOVERY AFTER AP SHUTDOWN. If station connectivity is lost after the AP
//    was shut down, restore the AP and captive DNS so the user retains a setup
//    path; update mode and report any recovery-startup errors.
//
// 8. BLACKOUT RETRY. When in AccessPoint mode with saved credentials, no AP
//    clients, and the retry interval elapsed, load credentials and queue a
//    non-blocking attempt. Update lastRetryMs when scheduling it. Do not retry
//    while an AP client is connected.
//
// Keep each pass short so the FreeRTOS task can yield regularly. Do not call
// connectToRouter() or scanNetworks() here; both methods block.

void NetworkManager::loop(){

}

// NetworkManager::startAccessPoint() - IMPLEMENTED.
// 1. Switch the radio to AP+STA mode so the setup hotspot and station interface can coexist.
// 2. Configure the access point IP, with that address as its gateway and a /24 subnet.
// 3. Read the device MAC address and remove its separators so the suffix contains only hex digits.
// 4. Check that the MAC string has at least four characters before taking its suffix.
// 5. Build the setup SSID from "IPEM-Plus-" and the final four MAC hex digits.
// 6. Start the setup access point using the generated SSID; omit a password for the open AP.
// 7. If a Wi-Fi setup step fails, return false instead of reporting that startup succeeded.
// 8. After the access point starts successfully, set the current mode to AccessPoint and return true.
//
// Remaining considerations:
// 1. Confirm 192.168.5.1 is the intended setup address; downstream code should
//    read WiFi.softAPIP() rather than repeat the literal.
// 2. WiFi.softAP() without a channel argument uses the default channel. Consider
//    selecting one explicitly for this dual-band part.
// Definition: NetworkManager::startAccessPoint()
bool NetworkManager::startAccessPoint() // Configure and start the setup SoftAP alongside STA mode.
{
    if (!WiFi.mode(WIFI_AP_STA)) // Enable AP+STA so the hotspot and station scan/connect can coexist.
    {
        lastError = "Failed to set Wi-Fi mode to AP+STA"; // Record the mode failure for getLastError().
        Serial.println("NetworkManager: failed to set Wi-Fi mode to AP+STA"); // Log mode failure to serial.
        return false; // Abort AP startup because the radio mode was not set.
    } 

    const IPAddress apIP(192, 168, 5, 1); // Define the setup AP address and gateway.
    const IPAddress subnet(255, 255, 255, 0); // Define the /24 subnet mask for setup clients.

    if (!WiFi.softAPConfig(apIP, apIP, subnet)) // Apply the static IP, gateway, and subnet to the SoftAP.
    {
        lastError = "Failed to configure access point IP, gateway, and subnet"; // Record the IP config failure.
        Serial.println("NetworkManager: failed to configure access point IP, gateway, and subnet"); // Log IP config failure.
        return false; // Abort AP startup because addressing failed.
    }

    String macAddress = WiFi.softAPmacAddress(); // Read the SoftAP MAC so the suffix matches the hotspot BSSID.
    macAddress.replace(":", ""); // Strip colon separators so only hex digits remain.

    if (macAddress.length() < 4) // Guard substring() against an unexpectedly short MAC string.
    {
        lastError = "MAC address too short to generate SSID suffix"; // Record the MAC failure for getLastError().
        Serial.println("NetworkManager: MAC address too short to generate SSID suffix"); // Log MAC failure.
        return false; // Abort AP startup because no valid SSID suffix can be built.
    }

    apSSID = "IPEM-Plus-"; // Start the setup SSID with the device prefix.
    apSSID += macAddress.substring(macAddress.length() - 4); // Append the last four hex digits of the MAC.

    if (!WiFi.softAP(apSSID.c_str())) // Start the open setup access point using the generated SSID.
    { 
        lastError = "Failed to start setup access point"; // Record the SoftAP failure for getLastError().
        Serial.println("NetworkManager: failed to start setup access point"); // Log SoftAP failure to serial.
        return false; // Abort AP startup because the hotspot did not come up.
    } 

    mode = NetworkManagerMode::AccessPoint; // Update manager state now that the SoftAP is active.
    return true; // Report AP startup success.
}

// NetworkManager::startCaptivePortal() - IMPLEMENTED.
// Uses the active AP address, starts wildcard DNS, and records startup failure
// without stopping the AP.

bool NetworkManager::startCaptivePortal() // Start wildcard DNS so portal clients resolve to the SoftAP.
{
    const IPAddress apIP = WiFi.softAPIP(); // Read the active SoftAP IP instead of hardcoding 192.168.5.1.

    if (!dnsServer.start(CaptivePortalDnsPort, "*", apIP)) // Start DNS on CaptivePortalDnsPort answering all domains with apIP.
    { // Open DNS start failure block.
        captivePortalStarted = false; // Keep state false so loop() does not poll an unstarted DNS server.
        lastError = "Failed to start captive portal DNS"; // Record the DNS failure for getLastError().
        Serial.println("NetworkManager: failed to start captive portal DNS"); // Log DNS failure to serial.
        return false; // Report failure while leaving the SoftAP running.
    } // Close DNS start failure block.

    captivePortalStarted = true; // Mark captive-portal DNS as active only after start() succeeds.
    return true; // Report captive-portal startup success.
}



// NetworkManager::stopCaptivePortal() - IMPLEMENTED; safe to call when not running.

void NetworkManager::stopCaptivePortal(){
    if (captivePortalStarted) {
        dnsServer.stop();
        captivePortalStarted = false;
    }
}

// Guide for implementing NetworkManager::connectToRouter(const String &, const String &, uint32_t):
// INTERNAL - make this private or remove it; it blocks for up to timeoutMs and
// must never be called from a web route or the recurring network loop.
// 1. Select station mode, start the connection, and poll WiFi.status().
// 2. Yield between polls and stop waiting when timeoutMs has elapsed.
// 3. Return true and update mode on success; set lastError and return false on
//    timeout or terminal failure.
// 4. Use only for an intentional boot-time blocking attempt before WebPortal
//    starts. Use requestConnect() for user-submitted credentials.

// Guide for implementing NetworkManager::requestConnect(const String &, const String &, uint32_t):
// 1. Reject a request if another connection is pending or mode is Connecting.
// 2. Validate SSID length (1-32) and password length (0 or 8-63); set lastError
//    and return false for invalid input.
// 3. Store credentials and timeout in the pending fields; set connectPending
//    true and mode to Connecting. Do not set connectStartMs until loop() calls
//    WiFi.begin(), so queue delay does not consume the connection timeout.
// 4. Do not write credentials to NVS here. Save them only after WL_CONNECTED.
// 5. Return immediately; loop() starts and monitors the attempt while keeping
//    the setup AP available.

// Guide for implementing NetworkManager::requestReboot(uint32_t delayMs):
// 1. Store rebootArmedMs = millis() and rebootDelayMs = delayMs, then set
//    rebootArmed = true.
// 2. Return immediately so the caller can finish sending its HTTP response.
// 3. loop() calls ESP.restart() once millis() - rebootArmedMs >= rebootDelayMs.
//    Store the start time, not an absolute deadline - see the TIMING convention.
// 4. Keep the 500 ms default no shorter; WebServer needs it to flush the
//    response before the radio goes down.

// Guide for implementing NetworkManager::disconnect():
// 1. Call WiFi.setAutoReconnect(false) FIRST. Otherwise the driver reconnects
//    immediately and silently undoes the disconnect that was just requested.
// 2. Call stopMDNS(); the address it advertises is about to become invalid.
// 3. Disconnect the station interface with WiFi.disconnect().
// 4. Set mode to AccessPoint if the AP is still active, otherwise to Idle.
// 5. Return whether the disconnect call succeeded.

// Guide for implementing NetworkManager::loadCredentials(String &ssid, String &password):
// 1. Open a local Preferences object on namespace "wifi" in read-only mode.
// 2. Read both values into temporary Strings and validate them before assigning
//    either output parameter.
// 3. Close Preferences on every path.
// 4. Return true only for an SSID of length 1-32 and a password of length 0 or
//    8-63. Leave outputs unchanged when returning false.

// Guide for implementing NetworkManager::saveCredentials(const String &ssid, const String &password):
// 1. Validate SSID length (1-32) and password length (0 or 8-63); do not write
//    invalid input to NVS.
// 2. Open a local Preferences object on namespace "wifi" in read-write mode.
// 3. Store both values and check that each putString() reports the full length.
// 4. Close Preferences on every path, set lastError if storage fails, and return
//    whether both values were stored successfully.
// 5. Call only after a connection succeeds; never persist unverified input.

// Guide for implementing NetworkManager::clearCredentials():
// 1. Open a local Preferences on namespace "wifi" read-write.
// 2. Call clear() to remove the whole namespace. That also drops any key left
//    behind by an earlier firmware revision, which removing "ssid" and
//    "password" individually would not.
// 3. Close Preferences and return the result of clear().
// 4. Set lastError on failure. Do not reboot here; the caller schedules it.

// Guide for implementing NetworkManager::hasSavedCredentials():
// 1. Use a local read-only Preferences object and inspect the saved SSID.
// 2. Return true only for an SSID of length 1-32.
// 3. Do not require a non-empty password; open networks legitimately have none.
// 4. Close Preferences before returning.

// Guide for implementing NetworkManager::startMDNS():
// 1. Return false unless the station interface is connected.
// 2. Start the hostname "ipem-plus" and advertise HTTP/TCP port 80.
// 3. Set mdnsStarted only after successful startup; record failures in lastError.
// 4. Re-start mDNS after reconnect if the service no longer advertises the host.
// 5. Add #include <ESPmDNS.h> when implementing this method.

// Guide for implementing NetworkManager::stopMDNS():
// 1. If mdnsStarted is true, call MDNS.end().
// 2. Set mdnsStarted false after stopping the service.
// 3. Must be safe to call when it was never started; do nothing in that case.

// Guide for implementing NetworkManager::scanNetworks(bool showHidden):
// INTERNAL - make this private (PENDING HEADER CHANGES note 4). A synchronous
// dual-band scan blocks for several seconds and would stall the web server.
// 1. Return WiFi.scanNetworks(false, showHidden) directly.
// 2. There are no existing callers; startScan() + getScanCount() replaces it.

// NetworkManager::startScan() - IMPLEMENTED.
// 1. Return true early when WiFi.scanComplete() == WIFI_SCAN_RUNNING. Read the
//    driver, not a cached flag.
// 2. Call clearScanResults() before starting. It must not run while a scan is
//    live: scanDelete() clears WIFI_SCANNING_BIT, which would hide the running
//    scan from the core's own guard and make esp_wifi_scan_start() fail. Step 1
//    is what prevents that.
// 3. Call WiFi.scanNetworks(true, showHidden). Async mode returns immediately.
// 4. A return of WIFI_SCAN_RUNNING (-1) means the scan was ACCEPTED.
//    WIFI_SCAN_FAILED (-2) is the only failure.
//    DO NOT write "return WiFi.scanNetworks(...) >= 0". That is always false on
//    success and makes begin() log a scan failure on every boot while the scan
//    is in fact running.
// 5. On WIFI_SCAN_FAILED record lastError and return false; otherwise return
//    true. Do NOT clear lastError on success - see the ERROR convention above.
// 5. On ESP32-C5 a scan covers both 2.4 GHz and 5 GHz and takes noticeably
//    longer than a single-band scan. That is exactly why this must stay async.

bool NetworkManager::startScan(bool showHidden)
{
    if (WiFi.scanComplete() == WIFI_SCAN_RUNNING)
    {
        return true; // A scan is already running; report that as success.
    }

    clearScanResults(); // Release any completed results still held on the heap.

    if (WiFi.scanNetworks(true, showHidden) == WIFI_SCAN_FAILED)
    {
        lastError = "Wi-Fi scan could not be started"; 
        Serial.println("NetworkManager: failed to start Wi-Fi scan");
        return false;
    }

    Serial.println("NetworkManager: Wi-Fi scan started"); // Results arrive in 2-4 s.
    return true;
}




// Guide for implementing NetworkManager::getScanCount() const:
// 1. Return WiFi.scanComplete() unchanged:
//      -1   -> a scan is currently running.
//      >= 0 -> scan completed; the value is the result count, including zero.
//      -2   -> no result is currently available, for example before a scan or
//              after clearScanResults(); a scan timeout also returns this value.
// 2. WebPortal should answer 202 while scanning. For -2, start or retry an
//    asynchronous scan and answer 202 rather than returning an empty result list.
// 3. Rate-limit retries if scan start repeatedly fails; do not launch one on
//    every rapid HTTP poll. Keep scan retry timing separate from lastRetryMs,
//    which is reserved for station blackout retries.
// 4. After a successful scan response is serialized, WebPortal calls
//    clearScanResults() to release the result buffer.

// NetworkManager::clearScanResults() - IMPLEMENTED.
// 1. Call WiFi.scanDelete() to free the stored results. It also clears both
//    scan status bits, so afterwards getScanCount() reports WIFI_SCAN_FAILED
//    (-2) - see that method's guide for why -2 is not an error.
// 2. Call this once WebPortal has serialised a completed scan. Results live on
//    the heap, and a board left polling the scan route without freeing them will
//    fragment memory over time.
// 3. Never call this while a scan is running; startScan()'s step 1 is the guard.

void NetworkManager::clearScanResults(){
    WiFi.scanDelete(); // Frees the heap-allocated results and clears both scan status bits.
}


// Guide for implementing NetworkManager::getScannedNetworkSSID(uint16_t index) const:
// 1. Read n = WiFi.scanComplete() and treat anything < 0 as "no results".
// 2. Return an empty String when n < 0 or index >= (uint16_t)n.
// 3. This method is const and cannot record lastError. Note that an empty SSID
//    is also legitimate for a hidden network, so it is not an unambiguous error
//    signal - callers must check getScanCount() before indexing.

// Guide for implementing NetworkManager::getScannedNetworkRSSI(uint16_t index) const:
// 1. Read n = WiFi.scanComplete() and treat anything < 0 as "no results".
// 2. Return WiFi.RSSI(index) for a valid index.
// 3. Return 0 for an invalid index. 0 dBm is not physically reachable here, so
//    it reads as "no data" without colliding with a real measurement.

// Guide for implementing NetworkManager::getScannedNetworkEncryption(uint16_t index) const:
// Before implementing, widen the return type in NetworkManager.h to int8_t:
// -1 means invalid index, 0 means open, and 1 means secured. Alternatively, keep
// bool and require every caller to validate the index before calling.
// 1. Read n = WiFi.scanComplete() and treat anything < 0 as "no results".
// 2. Return -1 for an invalid index.
// 3. Return 0 when WiFi.encryptionType(index) == WIFI_AUTH_OPEN, otherwise 1.
// 4. Never report "open" for an invalid index. The setup page would offer a
//    password-free join to a network that was never scanned.

// Guide for implementing NetworkManager::getScannedNetworkChannel(uint16_t index) const:
// 1. Read n = WiFi.scanComplete() and treat anything < 0 as "no results".
// 2. Return WiFi.channel(index) for a valid index.
// 3. Return 0 for an invalid index. There is no channel 0, so it is an
//    unambiguous sentinel.

// Guide for implementing NetworkManager::getApSSID() const:
// 1. Return the apSSID member stored when startAccessPoint() raised the AP.
// 2. Keep returning it after the AP has been shut down, so the setup page can
//    still tell the user which hotspot to rejoin if a connection later fails.

// Guide for implementing NetworkManager::getLastError() const:
// 1. Return the lastError member (REQUIRED PRIVATE STATE, above).
// 2. Keep the text short and user-facing. WebPortal puts it straight into the
//    status JSON and the setup page displays it verbatim.
// 3. WebPortal has to JSON-escape it, so avoid quotes and backslashes in the
//    messages recorded elsewhere in this file.

// Guide for implementing NetworkManager::isConnected() const:
// 1. Return WiFi.status() == WL_CONNECTED.
// 2. Read the driver, not the mode member. The two drift during an auto-reconnect
//    and this method is the authoritative one.

// Guide for implementing NetworkManager::isAccessPointActive() const:
// 1. Read WiFi.getMode() and return true when it includes the AP bit, that is
//    WIFI_AP or WIFI_AP_STA.
// 2. Do not infer this from the mode member. The AP stays up throughout a
//    Connecting attempt, and also after mode has moved to Station but before the
//    grace period has torn it down.

// Guide for implementing NetworkManager::getStatus() const:
// 1. Derive the reported mode from both the driver and interface state:
//      - station connected -> Station, unless a user connection is still pending
//      - connection pending -> Connecting
//      - AP active with no connection attempt -> AccessPoint
//      - neither interface active -> Idle
//    Do not report stale Station status after a disconnect.
// 2. Select SSID and IP to match the reported state. In AP+STA mode, prefer the
//    station SSID/IP only when connected; while connecting, report the setup AP
//    SSID/IP so the client can see which network it is currently using.
// 3. Set rssi = WiFi.RSSI() only when station-connected; otherwise use 0.
// 4. WebPortal also needs the AP address while in Station mode. Add getApIP()
//    to the header and return WiFi.softAPIP() rather than duplicating 192.168.5.1.

// Guide for implementing NetworkManager::clearCredentialsAndReboot():
// 1. Call clearCredentials(). If it fails, record lastError and return WITHOUT
//    rebooting. Rebooting after a failed wipe brings the board back still
//    provisioned, which looks like the reset silently did nothing.
// 2. Call requestReboot(500) so the caller can finish its HTTP response.
// 3. Do not call ESP.restart() here. loop() owns the restart.

// Guide for implementing NetworkManager::resetButtonRequested():
// 1. begin() must already have run pinMode(resetButtonPin, INPUT_PULLUP). This
//    method does not configure the pin.
// 2. Read the pin as active-low: LOW means pressed.
// 3. On a new press, set resetButtonPressedMs = millis() and
//    resetButtonWasPressed = true.
// 4. While it stays held, confirm the hold once
//    millis() - resetButtonPressedMs >= ResetHoldMs. See the TIMING convention.
// 5. Report the request on RELEASE after a confirmed hold, not at the instant the
//    5 s elapses. A button still held through the reboot would otherwise
//    re-trigger the wipe on the next boot, in a loop.
// 6. Clear resetButtonWasPressed on release whether or not the hold qualified, so
//    a short press does not leave a stale timestamp behind.
// 7. Return true exactly once per qualifying press. loop() performs the
//    credential clearing and schedules the reboot.
