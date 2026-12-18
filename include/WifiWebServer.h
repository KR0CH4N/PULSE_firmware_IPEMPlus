// header file for Wifi WebServer class, which provides a simple HTTP server for ESP32 devices with Wi-Fi connectivity.

#pragma once // Prevents this header from being included more than once in one compilation unit.
#include <WebServer.h> // Provides the WebServer class for handling HTTP requests and responses.
#include "NetworkManager.h" // Provides the NetworkManager class for managing Wi-Fi connections and access points.

// The WifiWebServer class encapsulates the functionality of a simple HTTP server that serves web pages and handles requests related to network management.
class WifiWebServer {
    public:
        explicit WifiWebServer(NetworkManager& networkManager); // Constructor that initializes the WifiWebServer with a reference to a NetworkManager instance.
        void begin(); // Initialize the web server.
        void loop(); // Handle incoming HTTP requests and manage the server loop.

    private:
        NetworkManager& networkManager; // Reference to the NetworkManager instance for managing Wi-Fi connections.
        WebServer server; // Instance of the WebServer class for handling HTTP requests.

        void handleStatus(); // Handle requests to "/api/wifi/status/".
        void handleScan(); // Handle requests to "/api/wifi/scan/".
        void handleRoot(); // Handle requests to the root URL ("/").
        void handleConnect(); // Handle requests to connect to a Wi-Fi network.
        void handleDisconnect(); // Handle requests to disconnect from the current Wi-Fi network.
        void handleNotFound(); // Handle requests to URLs that are not found.


};
