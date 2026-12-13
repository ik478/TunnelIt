#include <WiFi.h>
#include <WebServer.h>
#include <time.h>

#include "config.h"
#include "tunnel.h"

WebServer server(LOCAL_PORT);

// ---------------- local web server (what the tunnel exposes) ----------------

static const char PAGE[] PROGMEM =
  "<!doctype html><html><head><meta name=viewport content='width=device-width,initial-scale=1'>"
  "<title>ESP32 via TunnelIt</title></head>"
  "<body style='font-family:sans-serif;max-width:32rem;margin:2rem auto'>"
  "<h1>Hello from my ESP32</h1><p>Served through the tunnel.</p>"
  "<pre id=s>loading...</pre>"
  "<script>"
  "async function t(){try{const r=await fetch('/api/status');"
  "document.getElementById('s').textContent=JSON.stringify(await r.json(),null,2)}"
  "catch(e){document.getElementById('s').textContent='error: '+e}}"
  "t();setInterval(t,3000);"
  "</script></body></html>";

void handleRoot() {
  server.send_P(200, "text/html", PAGE);
}

void handleStatus() {
  char buf[200];
  snprintf(buf, sizeof(buf),
           "{\"uptime_s\":%lu,\"free_heap\":%u,\"min_free_heap\":%u,\"rssi\":%d}",
           millis() / 1000UL, (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap(),
           WiFi.RSSI());
  server.send(200, "application/json", buf);
}

// Send the body as Content-Type: text/plain so WebServer exposes it as "plain".
void handleEcho() {
  server.send(200, "text/plain", server.arg("plain"));
}

// ---------------- setup / loop ----------------

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\nTunnelIt ESP32 starting");

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);  // lower latency, keeps the link responsive
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("Connecting to Wi-Fi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print('.');
  }
  Serial.printf("\nIP address: %s\n", WiFi.localIP().toString().c_str());

  // TLS needs a correct clock
  configTime(0, 0, "pool.ntp.org", "time.google.com");
  Serial.print("Syncing time");
  for (int i = 0; i < 60 && time(nullptr) < 1700000000; i++) {
    delay(500);
    Serial.print('.');
  }
  Serial.println(time(nullptr) < 1700000000 ? "\nTime sync FAILED" : "\nTime synced");

  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/echo", HTTP_POST, handleEcho);
  server.begin();
  Serial.printf("Local web server on port %d\n", LOCAL_PORT);

  tunnelStart();
}

void loop() {
  server.handleClient();

  static unsigned long lastLog = 0;
  if (millis() - lastLog > 30000) {
    lastLog = millis();
    Serial.printf("free heap: %u, lowest ever: %u\n",
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap());
  }
  delay(1);
}
