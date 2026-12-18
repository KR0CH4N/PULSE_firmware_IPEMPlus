#include "WifiWebServer.h"

namespace
{
const char *networkModeName(NetworkManagerMode mode) // Returns a string representation of the current network mode for JSON responses.
{
    switch (mode)
    {
    case NetworkManagerMode::AccessPoint:
        return "AP";
    case NetworkManagerMode::Connecting:
        return "CONNECTING";
    case NetworkManagerMode::Station:
        return "STA";
    case NetworkManagerMode::Idle:
    default:
        return "IDLE";
    }
}

String jsonEscape(const String &value) // Escapes special characters in a string for safe inclusion in JSON responses.
{
    const char hex[] = "0123456789ABCDEF";
    String escaped;
    escaped.reserve(value.length() + 8);

    for (size_t i = 0; i < value.length(); ++i)
    {
        const uint8_t character = static_cast<uint8_t>(value[i]);
        switch (character)
        {
        case '"':
            escaped += "\\\"";
            break;
        case '\\':
            escaped += "\\\\";
            break;
        case '\b':
            escaped += "\\b";
            break;
        case '\f':
            escaped += "\\f";
            break;
        case '\n':
            escaped += "\\n";
            break;
        case '\r':
            escaped += "\\r";
            break;
        case '\t':
            escaped += "\\t";
            break;
        default:
            if (character < 0x20)
            {
                escaped += "\\u00";
                escaped += hex[character >> 4];
                escaped += hex[character & 0x0F];
            }
            else
            {
                escaped += static_cast<char>(character);
            }
            break;
        }
    }

    return escaped;
}
} // namespace

WifiWebServer::WifiWebServer(NetworkManager& networkManager)
    : networkManager(networkManager), server(80) // Initialize the WebServer on port 80.
{
}

void WifiWebServer::begin()
{
    server.on("/", HTTP_GET, [this]()
    {
        handleRoot();
    });
    server.on("/api/wifi/status/", HTTP_GET, [this]()
    {
        handleStatus();
    });
    server.on("/api/wifi/scan/", HTTP_GET, [this]()
    {
        handleScan();
    });
    server.on("/api/wifi/connect/", HTTP_POST, [this]()
    {
        handleConnect();
    });
    server.on("/api/wifi/disconnect/", HTTP_POST, [this]()
    {
        handleDisconnect();
    });
    server.onNotFound([this]()
    {
        handleNotFound();
    });
    server.begin();
}

void WifiWebServer::loop()
{
    server.handleClient();
}

void WifiWebServer::handleStatus()
{
    const NetworkManagerStatus status = networkManager.getStatus();
    const String escapedSsid = jsonEscape(status.ssid);
    const String escapedIp = jsonEscape(status.ip.toString());
    const String escapedApSsid = jsonEscape(networkManager.getApSSID());
    const String escapedLastError = jsonEscape(networkManager.getLastError());

    String response;
    response.reserve(escapedSsid.length() + escapedIp.length() +
                     escapedApSsid.length() + escapedLastError.length() + 96);
    response += "{\"mode\":\"";
    response += networkModeName(status.mode);
    response += "\",\"ssid\":\"";
    response += escapedSsid;
    response += "\",\"ip\":\"";
    response += escapedIp;
    response += "\",\"rssi\":";
    response += String(status.rssi);
    response += ",\"apSsid\":\"";
    response += escapedApSsid;
    response += "\",\"lastError\":\"";
    response += escapedLastError;
    response += "\"}";

    server.send(200, "application/json", response);
}

void WifiWebServer::handleScan()
{
    server.send(501, "application/json", "{\"error\":\"not_implemented\"}");
}

void WifiWebServer::handleRoot()
{
    server.send(503, "text/plain", "Setup page is not implemented yet");
}

void WifiWebServer::handleConnect()
{
    // Handle requests to connect to a Wi-Fi network.
    // This function should extract the SSID and password from the request,
    // call the NetworkManager's requestConnect method, and return an appropriate response.
}

void WifiWebServer::handleDisconnect()
{
    // Handle requests to disconnect from the current Wi-Fi network.
    // This function should call the NetworkManager's disconnect method
    // and return an appropriate response.
}

void WifiWebServer::handleNotFound()
{
    server.send(404, "text/plain", "Not found");
}