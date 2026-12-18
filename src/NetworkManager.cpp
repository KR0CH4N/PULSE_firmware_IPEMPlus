
#include <Arduino.h>    // Provides Arduino types such as String, IPAddress, and fixed-width integer types.
#include <DNSServer.h>  // Provides the DNS server used to redirect captive-portal requests.
#include <Preferences.h> // Provides access to ESP32 non-volatile storage for saved Wi-Fi credentials.
#include <WiFi.h>       // Provides Wi-Fi interfaces and types used by the network manager.

#include "NetworkManager.h"

namespace
{
bool credentialsValid(const String &ssid, const String &password)
{
    const size_t ssidLength = ssid.length();
    const size_t passwordLength = password.length();
    return ssidLength >= 1 && ssidLength <= 32 &&
           (passwordLength == 0 || (passwordLength >= 8 && passwordLength <= 63));
}

bool isConnectionError(const String &error)
{
    return error == "Invalid network name or password length" ||
           error == "Connection timeout must be greater than zero" ||
           error == "Wrong password or the router refused the connection" ||
           error == "Network not found" ||
           error == "Could not connect to that network";
}

constexpr uint32_t BlackoutRetryIntervalMs = 180000;
}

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
//    from the single FreeRTOS network task created in main.cpp. getStatus() and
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
//   uint32_t resetButtonPressedMs = 0; // millis() when current press began.
//   bool     resetButtonWasPressed = false;
//   bool     resetButtonHoldQualified = false;
//   bool     stationLost = false;       // Sustained station-loss recovery in progress.
//   uint32_t stationLostMs = 0;
//   String   lastError;                // Most recent user-displayable failure.
//   String   pendingSSID;              // SSID awaiting a connection attempt.
//   String   pendingPassword;          // Password awaiting a connection attempt.
//   uint32_t pendingTimeoutMs = 0;     // Timeout allowed for the pending attempt.
//   uint32_t connectStartMs = 0;       // millis() when the attempt began.
//   bool     connectPending = false;   // A requestConnect() awaits loop().
//   bool     connectSawDisconnected = false; // Requires a new association before accepting success.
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
// HEADER OWNERSHIP NOTES - UPDATED
// ============================================================================
//   Preferences is included here and opened locally for each credential
//   transaction. The reset pin has no hard-coded default, and copy construction
//   and assignment are deleted because this class owns a DNSServer and mutable
//   Wi-Fi state. apPassword remains available pending the setup-AP security
//   decision in the implementation plan.
// ============================================================================

// Constructor - IMPLEMENTED. Stores the reset pin; hardware setup remains in begin().
NetworkManager::NetworkManager(uint8_t resetButtonPin)
    : resetButtonPin(resetButtonPin) // Store the reset button pin; other members keep their defaults.
{ // Open constructor body.
} // Close constructor body without hardware calls.

// Initialize networking; try saved station credentials before falling back to AP.
// The station attempt is bounded by stationTimeoutMs and runs before the portal starts.
bool NetworkManager::begin(uint32_t stationTimeoutMs) // Initialize network hardware and startup state.
{
    pinMode(resetButtonPin, INPUT_PULLUP); // Pull the reset pin up before any task polls it.
    WiFi.persistent(false); // Stop the Wi-Fi stack from auto-saving credentials to flash.

    String ssid;
    String password;
    if (hasSavedCredentials())
    {
        if (!loadCredentials(ssid, password))
        {
            lastError = "Saved Wi-Fi credentials are invalid or unavailable";
        }
        else if (connectToRouter(ssid, password, stationTimeoutMs))
        {
            return true;
        }

        lastRetryMs = millis();
    }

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
// 1. DEFERRED REBOOT - IMPLEMENTED. If due, call ESP.restart() and return.
//
// 2. CAPTIVE DNS - IMPLEMENTED. If captivePortalStarted, call
//    dnsServer.processNextRequest() once; do not drain requests in a loop.
//
// 3. RESET BUTTON - IMPLEMENTED. On a qualifying release, clear credentials
//    and schedule requestReboot(). If clearing fails, keep the error and do not reboot.
//
// 4. START A QUEUED CONNECTION - IMPLEMENTED. Wait for any active scan to finish,
//    then call WiFi.begin() with pending credentials. Start the timeout at that
//    point and do not wait for the connection to finish.
//
// 5. MONITOR THE CONNECTION - PARTIALLY IMPLEMENTED. The attempt is monitored
//    without blocking; credentials are saved on success, and timeout/terminal
//    failures restore the AP. mDNS and the AP grace timer remain to be added.
//
// 6. AP GRACE PERIOD. If the grace period elapsed and the station is still
//    connected, stop captive DNS, shut down the AP, switch to WIFI_STA, and
//    disarm the timer. If the station disconnected before shutdown, disarm the
//    timer and keep the AP available.
//
// 7. RECOVERY AFTER AP SHUTDOWN - IMPLEMENTED. If station connectivity is lost,
//    restore the AP and captive DNS so the user retains a setup path.
//
// 8. BLACKOUT RETRY - IMPLEMENTED. When in AccessPoint mode with saved
//    credentials, no AP clients, and the retry interval elapsed, load
//    credentials and queue a non-blocking attempt. Do not retry with AP clients.
//
// Keep each pass short so the FreeRTOS task can yield regularly. The blocking
// connectToRouter() helper is reserved for startup and must not be called here.

void NetworkManager::loop()
{
    if (rebootArmed && millis() - rebootArmedMs >= rebootDelayMs)
    {
        ESP.restart();
        return;
    }

    if (captivePortalStarted)
    {
        dnsServer.processNextRequest();
    }

    if (resetButtonRequested())
    {
        if (clearCredentials())
        {
            requestReboot();
        }
        return;
    }

    if (mode == NetworkManagerMode::Station && !isAccessPointActive())
    {
        if (isConnected())
        {
            stationLost = false;
        }
        else if (!stationLost)
        {
            stationLost = true;
            stationLostMs = millis();
        }
        else if (millis() - stationLostMs >= StationLossGraceMs)
        {
            stationLost = false;
            WiFi.setAutoReconnect(false);
            if (!startAccessPoint())
            {
                mode = NetworkManagerMode::Idle;
                return;
            }
            if (!startCaptivePortal())
            {
                Serial.println("NetworkManager: failed to restart captive portal DNS after station loss");
            }
            mode = NetworkManagerMode::AccessPoint;
            lastRetryMs = millis();
        }
    }

    if (connectPending)
    {
        if (WiFi.scanComplete() == WIFI_SCAN_RUNNING)
        {
            // Keep the request queued; its connection timeout starts after the scan.
            return;
        }

        if (isConnectionError(lastError))
        {
            lastError = "";
        }

        if ((WiFi.getMode() & WIFI_AP) == 0)
        {
            if (!startAccessPoint())
            {
                pendingSSID = "";
                pendingPassword = "";
                pendingTimeoutMs = 0;
                connectPending = false;
                connectSawDisconnected = false;
                mode = WiFi.status() == WL_CONNECTED
                    ? NetworkManagerMode::Station
                    : NetworkManagerMode::Idle;
                return;
            }

            if (!captivePortalStarted)
            {
                startCaptivePortal();
            }
        }

        mode = NetworkManagerMode::Connecting;
        WiFi.setAutoReconnect(false);
        connectSawDisconnected = WiFi.status() != WL_CONNECTED;
        WiFi.disconnect(false, false);
        if (WiFi.status() != WL_CONNECTED)
        {
            connectSawDisconnected = true;
        }
        WiFi.begin(pendingSSID.c_str(), pendingPassword.c_str());
        connectStartMs = millis();
        connectPending = false;
        return;
    }

    if (mode != NetworkManagerMode::Connecting || connectPending)
    {
        if (mode == NetworkManagerMode::AccessPoint &&
            WiFi.softAPgetStationNum() == 0 &&
            millis() - lastRetryMs >= BlackoutRetryIntervalMs)
        {
            String ssid;
            String password;
            lastRetryMs = millis();
            if (hasSavedCredentials())
            {
                if (loadCredentials(ssid, password))
                {
                    requestConnect(ssid, password);
                }
                else
                {
                    lastError = "Saved Wi-Fi credentials are invalid or unavailable";
                }
            }
        }
        return;
    }

    const wl_status_t status = WiFi.status();
    if (status != WL_CONNECTED)
    {
        connectSawDisconnected = true;
    }

    if (status == WL_CONNECTED && connectSawDisconnected && WiFi.SSID() == pendingSSID)
    {
        WiFi.setAutoReconnect(true);
        if (isConnectionError(lastError))
        {
            lastError = "";
        }

        if (!saveCredentials(pendingSSID, pendingPassword))
        {
            Serial.println("NetworkManager: connected, but credentials were not saved");
        }

        pendingSSID = "";
        pendingPassword = "";
        pendingTimeoutMs = 0;
        connectSawDisconnected = false;
        stationLost = false;
        mode = NetworkManagerMode::Station;
        return;
    }

    const bool terminalFailure = status == WL_CONNECT_FAILED || status == WL_NO_SSID_AVAIL;
    const bool timedOut = millis() - connectStartMs >= pendingTimeoutMs;
    if (!terminalFailure && !timedOut)
    {
        return;
    }

    if (status == WL_CONNECT_FAILED)
    {
        lastError = "Wrong password or the router refused the connection";
    }
    else if (status == WL_NO_SSID_AVAIL)
    {
        lastError = "Network not found";
    }
    else
    {
        lastError = "Could not connect to that network";
    }

    WiFi.setAutoReconnect(false);
    WiFi.disconnect(false, false);
    pendingSSID = "";
    pendingPassword = "";
    pendingTimeoutMs = 0;
    connectPending = false;
    connectSawDisconnected = false;

    if ((WiFi.getMode() & WIFI_AP) == 0 && !startAccessPoint())
    {
        mode = NetworkManagerMode::Idle;
        return;
    }

    if (!captivePortalStarted)
    {
        startCaptivePortal();
    }
    mode = NetworkManagerMode::AccessPoint;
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

// NetworkManager::connectToRouter() - IMPLEMENTED for bounded boot-time attempts.
// INTERNAL - make this private or remove it; it blocks for up to timeoutMs and
// must never be called from a web route or the recurring network loop.
// 1. Select station mode, start the connection, and poll WiFi.status().
// 2. Yield between polls and stop waiting when timeoutMs has elapsed.
// 3. Return true and update mode on success; set lastError and return false on
//    timeout or terminal failure.
// Use only for the intentional boot-time blocking attempt. User requests use
// requestConnect() and are processed asynchronously by loop().
bool NetworkManager::connectToRouter(const String &ssid, const String &password, uint32_t timeoutMs)
{
    if (!credentialsValid(ssid, password))
    {
        lastError = "Invalid network name or password length";
        return false;
    }

    WiFi.setAutoReconnect(false);
    if (!WiFi.mode(WIFI_STA))
    {
        lastError = "Failed to set Wi-Fi mode to station";
        mode = NetworkManagerMode::Idle;
        return false;
    }

    WiFi.disconnect(false, false);
    mode = NetworkManagerMode::Connecting;
    connectSawDisconnected = true;
    WiFi.begin(ssid.c_str(), password.c_str());
    const uint32_t startedMs = millis();

    while (millis() - startedMs < timeoutMs)
    {
        if (WiFi.status() == WL_CONNECTED && WiFi.SSID() == ssid)
        {
            WiFi.setAutoReconnect(true);
            if (isConnectionError(lastError))
            {
                lastError = "";
            }
            mode = NetworkManagerMode::Station;
            connectSawDisconnected = false;
            stationLost = false;
            return true;
        }
        delay(100);
    }

    const wl_status_t status = WiFi.status();
    if (status == WL_NO_SSID_AVAIL)
    {
        lastError = "Network not found";
    }
    else if (status == WL_CONNECT_FAILED)
    {
        lastError = "Wrong password or the router refused the connection";
    }
    else
    {
        lastError = "Could not connect to that network";
    }

    WiFi.setAutoReconnect(false);
    WiFi.disconnect(false, false);
    mode = NetworkManagerMode::Idle;
    connectSawDisconnected = false;
    return false;
}

// NetworkManager::requestConnect() - IMPLEMENTED.
// 1. Reject a request if another connection is pending or mode is Connecting.
// 2. Validate SSID, password, and nonzero timeout; report rejected requests.
// 3. Store credentials and timeout in the pending fields; set connectPending
//    true and mode to Connecting. Do not set connectStartMs until loop() calls
//    WiFi.begin(), so queue delay does not consume the connection timeout.
// 4. Do not write credentials to NVS here. Save them only after WL_CONNECTED.
// 5. Return immediately; loop() starts and monitors the attempt while keeping
//    the setup AP available.
bool NetworkManager::requestConnect(const String &ssid, const String &password, uint32_t timeoutMs)
{
    if (connectPending || mode == NetworkManagerMode::Connecting)
    {
        return false;
    }

    if (!credentialsValid(ssid, password))
    {
        lastError = "Invalid network name or password length";
        return false;
    }

    if (timeoutMs == 0)
    {
        lastError = "Connection timeout must be greater than zero";
        return false;
    }

    pendingSSID = ssid;
    pendingPassword = password;
    pendingTimeoutMs = timeoutMs;
    connectPending = true;
    mode = NetworkManagerMode::Connecting;
    return true;
}

// NetworkManager::requestReboot() - IMPLEMENTED.
// 1. Store rebootArmedMs = millis() and rebootDelayMs = delayMs, then set
//    rebootArmed = true.
// 2. Return immediately so the caller can finish sending its HTTP response.
// 3. loop() calls ESP.restart() once millis() - rebootArmedMs >= rebootDelayMs.
//    Store the start time, not an absolute deadline - see the TIMING convention.
// 4. Keep the 500 ms default no shorter; WebServer needs it to flush the
//    response before the radio goes down.
void NetworkManager::requestReboot(uint32_t delayMs)
{
    rebootArmedMs = millis();
    rebootDelayMs = delayMs;
    rebootArmed = true;
}

// Guide for implementing NetworkManager::disconnect():
// 1. Call WiFi.setAutoReconnect(false) FIRST. Otherwise the driver reconnects
//    immediately and silently undoes the disconnect that was just requested.
// 2. Call stopMDNS(); the address it advertises is about to become invalid.
// 3. Disconnect the station interface with WiFi.disconnect().
// 4. Set mode to AccessPoint if the AP is still active, otherwise to Idle.
// 5. Return whether the disconnect call succeeded.

// NetworkManager::loadCredentials() - IMPLEMENTED.
// 1. Open a local Preferences object on namespace "wifi" in read-only mode.
// 2. Read both values into temporary Strings and validate them before assigning
//    either output parameter.
// 3. Close Preferences on every path.
// 4. Return true only for an SSID of length 1-32 and a password of length 0 or
//    8-63. Leave outputs unchanged when returning false.

bool NetworkManager::loadCredentials(String &ssid, String &password)
{
    Preferences prefs;
    if (!prefs.begin("wifi", true))
    {
        return false;
    }

    const String savedSSID = prefs.getString("ssid", "");
    const String savedPassword = prefs.getString("password", "");
    prefs.end();

    if (!credentialsValid(savedSSID, savedPassword))
    {
        return false;
    }

    ssid = savedSSID;
    password = savedPassword;
    return true;
}

// NetworkManager::saveCredentials() - IMPLEMENTED.
// 1. Validate SSID length (1-32) and password length (0 or 8-63); do not write
//    invalid input to NVS.
// 2. Open a local Preferences object on namespace "wifi" in read-write mode.
// 3. Store and verify both values. An empty password's putString() return value
//    is zero even when the write succeeds, so verify the stored key/value too.
// 4. Close Preferences on every path, set lastError if storage fails, and return
//    whether both values were stored successfully.
// 5. Call only after a connection succeeds; never persist unverified input.

bool NetworkManager::saveCredentials(const String &ssid, const String &password)
{
    if (!credentialsValid(ssid, password))
    {
        lastError = "Invalid network name or password length";
        return false;
    }

    Preferences prefs;
    if (!prefs.begin("wifi", false))
    {
        lastError = "Could not open credential storage";
        return false;
    }

    const size_t ssidWritten = prefs.putString("ssid", ssid);
    const size_t passwordWritten = prefs.putString("password", password);
    const bool ssidStored = ssidWritten == ssid.length() &&
                            prefs.isKey("ssid") &&
                            prefs.getString("ssid", "") == ssid;
    const bool passwordStored = prefs.isKey("password") &&
                                prefs.getString("password", "") == password &&
                                (password.length() == 0 || passwordWritten == password.length());
    prefs.end();

    if (!ssidStored || !passwordStored)
    {
        lastError = "Could not save Wi-Fi credentials";
        return false;
    }

    return true;
}

// NetworkManager::clearCredentials() - IMPLEMENTED.
// 1. Open a local Preferences on namespace "wifi" read-write.
// 2. Call clear() to remove the whole namespace. That also drops any key left
//    behind by an earlier firmware revision, which removing "ssid" and
//    "password" individually would not.
// 3. Close Preferences and return the result of clear().
// 4. Set lastError on failure. Do not reboot here; the caller schedules it.
bool NetworkManager::clearCredentials()
{
    Preferences prefs;
    if (!prefs.begin("wifi", false))
    {
        lastError = "Could not open credential storage";
        return false;
    }

    const bool cleared = prefs.clear();
    prefs.end();
    if (!cleared)
    {
        lastError = "Could not clear saved Wi-Fi credentials";
        return false;
    }

    return true;
}

// NetworkManager::hasSavedCredentials() - IMPLEMENTED.
// 1. Use a local read-only Preferences object and inspect the saved SSID.
// 2. Return true only for an SSID of length 1-32.
// 3. Do not require a non-empty password; open networks legitimately have none.
// 4. Close Preferences before returning.
bool NetworkManager::hasSavedCredentials()
{
    Preferences prefs;
    if (!prefs.begin("wifi", true))
    {
        return false;
    }

    const String ssid = prefs.getString("ssid", "");
    prefs.end();
    return ssid.length() >= 1 && ssid.length() <= 32;
}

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

// NetworkManager::startScan() - IMPLEMENTED.
// 1. Refuse to start a scan while a router connection is pending or active.
// 2. Return true early when WiFi.scanComplete() == WIFI_SCAN_RUNNING. Read the
//    driver, not a cached flag.
// 3. Call clearScanResults() before starting. It must not run while a scan is
//    live: scanDelete() clears WIFI_SCANNING_BIT, which would hide the running
//    scan from the core's own guard and make esp_wifi_scan_start() fail. Step 2
//    is what prevents that.
// 4. Call WiFi.scanNetworks(true, showHidden). Async mode returns immediately.
// 5. A return of WIFI_SCAN_RUNNING (-1) means the scan was ACCEPTED.
//    WIFI_SCAN_FAILED (-2) is the only failure.
//    DO NOT write "return WiFi.scanNetworks(...) >= 0". That is always false on
//    success and makes begin() log a scan failure on every boot while the scan
//    is in fact running.
// 6. On WIFI_SCAN_FAILED record lastError and return false; otherwise return
//    true. Do NOT clear lastError on success - see the ERROR convention above.
// 7. On ESP32-C5 a scan covers both 2.4 GHz and 5 GHz and takes noticeably
//    longer than a single-band scan. That is exactly why this must stay async.

bool NetworkManager::startScan(bool showHidden)
{
    if (mode == NetworkManagerMode::Connecting || connectPending)
    {
        return false;
    }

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




// NetworkManager::getScanCount() - IMPLEMENTED.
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
int16_t NetworkManager::getScanCount() const {
    return WiFi.scanComplete(); // Return the driver-reported scan status and count directly.
}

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


// NetworkManager::getScannedNetworkSSID() - IMPLEMENTED.
// Returns an empty String when results are unavailable or the index is invalid.
// Callers should check getScanCount(), since hidden networks may also have an empty SSID.
String NetworkManager::getScannedNetworkSSID(uint16_t index) const
{
    const int16_t scanCount = WiFi.scanComplete();
    if (scanCount < 0 || index >= static_cast<uint16_t>(scanCount))
    {
        return String();
    }

    return WiFi.SSID(static_cast<uint8_t>(index));
}

// NetworkManager::getScannedNetworkRSSI() - IMPLEMENTED.
// 1. Read n = WiFi.scanComplete() and treat anything < 0 as "no results".
// 2. Return WiFi.RSSI(index) for a valid index.
// 3. Return 0 for an invalid index. 0 dBm is not physically reachable here, so
//    it reads as "no data" without colliding with a real measurement.

int32_t NetworkManager::getScannedNetworkRSSI(uint16_t index) const
{
    const int16_t n = WiFi.scanComplete();
    if (n < 0 || index >= static_cast<uint16_t>(n))
    {
        return 0; // 0 = no data
    }

    return WiFi.RSSI(static_cast<uint8_t>(index));
}

// NetworkManager::getScannedNetworkEncryption() - IMPLEMENTED.
// Returns -1 for an invalid index, 0 for an open network, and 1 for a secured network.
int8_t NetworkManager::getScannedNetworkEncryption(uint16_t index) const
{
    const int16_t n = WiFi.scanComplete();
    if (n < 0 || index >= static_cast<uint16_t>(n))
    {
        return -1;
    }

    return WiFi.encryptionType(static_cast<uint8_t>(index)) == WIFI_AUTH_OPEN ? 0 : 1;
}

// NetworkManager::getScannedNetworkChannel() - IMPLEMENTED.
uint8_t NetworkManager::getScannedNetworkChannel(uint16_t index) const
{
    const int16_t n = WiFi.scanComplete();
    if (n < 0 || index >= static_cast<uint16_t>(n))
    {
        return 0; // no channel 0
    }

    return WiFi.channel(static_cast<uint8_t>(index));
}

// Status accessors - IMPLEMENTED.
bool NetworkManager::isConnected() const
{
    return WiFi.status() == WL_CONNECTED;
}

bool NetworkManager::isAccessPointActive() const
{
    return (WiFi.getMode() & WIFI_AP) != 0;
}

String NetworkManager::getApSSID() const
{
    return apSSID;
}

IPAddress NetworkManager::getApIP() const
{
    return WiFi.softAPIP();
}

String NetworkManager::getLastError() const
{
    return lastError;
}

NetworkManagerStatus NetworkManager::getStatus() const
{
    NetworkManagerStatus status;
    const bool stationConnected = isConnected();
    const bool apActive = isAccessPointActive();
    const bool connectionPending = connectPending || mode == NetworkManagerMode::Connecting;

    if (connectionPending)
    {
        status.mode = NetworkManagerMode::Connecting;
    }
    else if (stationConnected)
    {
        status.mode = NetworkManagerMode::Station;
    }
    else if (apActive)
    {
        status.mode = NetworkManagerMode::AccessPoint;
    }
    else
    {
        status.mode = NetworkManagerMode::Idle;
    }

    if (status.mode == NetworkManagerMode::Station)
    {
        status.ssid = WiFi.SSID();
        status.ip = WiFi.localIP();
        status.rssi = WiFi.RSSI();
    }
    else if (apActive)
    {
        status.ssid = getApSSID();
        status.ip = getApIP();
    }

    return status;
}

// NetworkManager::clearCredentialsAndReboot() - IMPLEMENTED.
// 1. Call clearCredentials(). If it fails, record lastError and return WITHOUT
//    rebooting. Rebooting after a failed wipe brings the board back still
//    provisioned, which looks like the reset silently did nothing.
// 2. Call requestReboot(500) so the caller can finish its HTTP response.
// 3. Do not call ESP.restart() here. loop() owns the restart.
void NetworkManager::clearCredentialsAndReboot()
{
    if (!clearCredentials())
    {
        return;
    }

    requestReboot();
}

// NetworkManager::resetButtonRequested() - IMPLEMENTED.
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
bool NetworkManager::resetButtonRequested()
{
    const bool pressed = digitalRead(resetButtonPin) == LOW;
    if (pressed)
    {
        if (!resetButtonWasPressed)
        {
            resetButtonPressedMs = millis();
            resetButtonWasPressed = true;
            resetButtonHoldQualified = false;
        }

        if (millis() - resetButtonPressedMs >= ResetHoldMs)
        {
            resetButtonHoldQualified = true;
        }

        return false;
    }

    const bool resetRequested = resetButtonWasPressed && resetButtonHoldQualified;
    resetButtonWasPressed = false;
    resetButtonHoldQualified = false;
    resetButtonPressedMs = 0;
    return resetRequested;
}
