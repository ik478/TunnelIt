/*
 * TunnelIt ESP32 client (Arduino)
 *
 * Connects to the relay over WSS and replays each request the relay pushes
 * down the link against the local web server (LOCAL_HOST:LOCAL_PORT).
 *
 * Frame layout (binary): [type:1][stream id:4 big-endian][payload...]
 * Must match relay/protocol.js.
 *
 * Everything below runs in ONE FreeRTOS task, so no locking is needed.
 * The local WebServer runs in the normal Arduino loop(), which is why the
 * request can be forwarded to it without deadlocking.
 */
#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WebSocketsClient.h>
#include <ArduinoJson.h>

#include "config.h"
#include "tunnel.h"

// Optional: create root_ca.h (see instructions) to verify the relay's certificate.
#if __has_include("root_ca.h")
#include "root_ca.h"
#define HAVE_ROOT_CA 1
#endif

// frame types
enum : uint8_t {
  T_HELLO = 1,
  T_HELLO_OK = 2,
  T_REQ_HEAD = 3,
  T_RESP_HEAD = 4,
  T_DATA = 5,
  T_END = 6,
  T_RST = 7,
};

constexpr size_t FRAME_HDR = 5;
constexpr size_t CHUNK = 1024;     // max payload per frame we send
constexpr int MAX_SLOTS = 4;       // concurrent streams (relay allows 4)
constexpr size_t MAX_BODY = 4096;  // biggest request body we buffer

struct Slot {
  bool used;
  bool ready;      // request fully received, waiting in queue
  bool cancelled;  // relay reset it
  bool tooBig;
  uint32_t sid;
  char method[8];
  char path[256];
  char ctype[256];
  char auth[256];
  char cookie[256];
  uint8_t *body;
  size_t bodyLen;
};

static Slot slots[MAX_SLOTS];
static int queueIdx[MAX_SLOTS];
static int qHead = 0, qCount = 0;

static WebSocketsClient ws;
static uint8_t txbuf[FRAME_HDR + CHUNK];

// ---------------------------------------------------------------- sending

static bool sendFrame(uint8_t type, uint32_t sid, const uint8_t *p, size_t n) {
  if (n > CHUNK) n = CHUNK;
  txbuf[0] = type;
  txbuf[1] = (sid >> 24) & 0xff;
  txbuf[2] = (sid >> 16) & 0xff;
  txbuf[3] = (sid >> 8) & 0xff;
  txbuf[4] = sid & 0xff;
  if (n) memcpy(txbuf + FRAME_HDR, p, n);
  return ws.sendBIN(txbuf, FRAME_HDR + n);
}

// Answer a stream with a bare status and no body.
static void reject(uint32_t sid, int status) {
  char head[48];
  int n = snprintf(head, sizeof(head), "{\"status\":%d,\"headers\":{}}", status);
  sendFrame(T_RESP_HEAD, sid, (const uint8_t *)head, n);
  sendFrame(T_END, sid, nullptr, 0);
}

// ---------------------------------------------------------------- slots

static Slot *findSlot(uint32_t sid) {
  for (int i = 0; i < MAX_SLOTS; i++) {
    if (slots[i].used && !slots[i].cancelled && slots[i].sid == sid) return &slots[i];
  }
  return nullptr;
}

static Slot *allocSlot(uint32_t sid) {
  if (findSlot(sid)) return nullptr;  // duplicate stream id
  for (int i = 0; i < MAX_SLOTS; i++) {
    if (!slots[i].used) {
      memset(&slots[i], 0, sizeof(Slot));
      slots[i].used = true;
      slots[i].sid = sid;
      return &slots[i];
    }
  }
  return nullptr;
}

static void freeSlot(Slot *s) {
  free(s->body);
  memset(s, 0, sizeof(Slot));
}

static void clearAllSlots() {
  for (int i = 0; i < MAX_SLOTS; i++) {
    if (slots[i].used) freeSlot(&slots[i]);
  }
  qHead = 0;
  qCount = 0;
}

static void qPush(int idx) {
  queueIdx[(qHead + qCount) % MAX_SLOTS] = idx;
  qCount++;
}

static int qPop() {
  int idx = queueIdx[qHead];
  qHead = (qHead + 1) % MAX_SLOTS;
  qCount--;
  return idx;
}

// ---------------------------------------------------------------- incoming frames

static void copyHdr(JsonVariantConst headers, const char *name, char *dst, size_t cap) {
  const char *v = headers[name] | "";
  if (*v && strlen(v) < cap) snprintf(dst, cap, "%s", v);
}

static void onReqHead(uint32_t sid, const uint8_t *p, size_t len) {
  JsonDocument doc;
  if (deserializeJson(doc, (const char *)p, len)) {
    reject(sid, 400);
    return;
  }
  const char *method = doc["method"] | "";
  const char *path = doc["path"] | "";
  if (!*method || !*path || strlen(method) >= sizeof(Slot::method) ||
      strlen(path) >= sizeof(Slot::path)) {
    reject(sid, 414);
    return;
  }
  Slot *s = allocSlot(sid);
  if (!s) {
    reject(sid, 503);
    return;
  }
  snprintf(s->method, sizeof(s->method), "%s", method);
  snprintf(s->path, sizeof(s->path), "%s", path);
  JsonVariantConst h = doc["headers"];
  copyHdr(h, "content-type", s->ctype, sizeof(s->ctype));
  copyHdr(h, "authorization", s->auth, sizeof(s->auth));
  copyHdr(h, "cookie", s->cookie, sizeof(s->cookie));
}

static void onData(uint32_t sid, const uint8_t *p, size_t len) {
  Slot *s = findSlot(sid);
  if (!s || s->ready || s->tooBig) return;
  if (!s->body) s->body = (uint8_t *)malloc(MAX_BODY);
  if (!s->body || s->bodyLen + len > MAX_BODY) {
    free(s->body);
    s->body = nullptr;
    s->bodyLen = 0;
    s->tooBig = true;
    return;
  }
  memcpy(s->body + s->bodyLen, p, len);
  s->bodyLen += len;
}

static void onEnd(uint32_t sid) {
  Slot *s = findSlot(sid);
  if (!s || s->ready) return;
  if (s->tooBig) {
    freeSlot(s);
    reject(sid, 413);
    return;
  }
  s->ready = true;
  qPush((int)(s - slots));
}

static void onRst(uint32_t sid) {
  Slot *s = findSlot(sid);
  if (!s) return;
  if (!s->ready) {
    freeSlot(s);
  } else {
    s->cancelled = true;  // still queued: skipped when its turn comes
  }
}

static void handleFrame(const uint8_t *f, size_t len) {
  if (len < FRAME_HDR) return;
  uint8_t type = f[0];
  uint32_t sid = ((uint32_t)f[1] << 24) | ((uint32_t)f[2] << 16) |
                 ((uint32_t)f[3] << 8) | (uint32_t)f[4];
  const uint8_t *p = f + FRAME_HDR;
  size_t plen = len - FRAME_HDR;

  switch (type) {
    case T_HELLO_OK:
      Serial.printf("[tunnel] registered: %.*s\n", (int)plen, (const char *)p);
      break;
    case T_REQ_HEAD: onReqHead(sid, p, plen); break;
    case T_DATA: onData(sid, p, plen); break;
    case T_END: onEnd(sid); break;
    case T_RST: onRst(sid); break;
    default: Serial.printf("[tunnel] unknown frame type %u\n", type);
  }
}

static void onWsEvent(WStype_t type, uint8_t *payload, size_t length) {
  switch (type) {
    case WStype_CONNECTED: {
      Serial.println("[tunnel] connected to relay, sending hello");
      char hello[300];
      int n = snprintf(hello, sizeof(hello),
                       "{\"v\":1,\"id\":\"%s\",\"token\":\"%s\"}", DEVICE_ID, DEVICE_TOKEN);
      sendFrame(T_HELLO, 0, (const uint8_t *)hello, n);
      break;
    }
    case WStype_DISCONNECTED:
      Serial.println("[tunnel] disconnected, will retry");
      clearAllSlots();
      break;
    case WStype_BIN:
      handleFrame(payload, length);
      break;
    case WStype_ERROR:
      Serial.println("[tunnel] websocket error");
      break;
    default:
      break;
  }
}

// ---------------------------------------------------------------- forwarding

// A Stream that turns everything written to it into DATA frames.
class FrameSink : public Stream {
 public:
  uint32_t sid = 0;
  bool ok = true;

  size_t write(const uint8_t *buf, size_t n) override {
    size_t off = 0;
    while (off < n) {
      size_t c = (n - off) < CHUNK ? (n - off) : CHUNK;
      if (!sendFrame(T_DATA, sid, buf + off, c)) {
        ok = false;
        return off;
      }
      off += c;
    }
    return n;
  }
  size_t write(uint8_t b) override { return write(&b, 1); }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
};

static void runRequest(Slot *s) {
  const uint32_t sid = s->sid;
  const bool isHead = strcmp(s->method, "HEAD") == 0;

  Serial.printf("[tunnel] stream %u: %s %s\n", (unsigned)sid, s->method, s->path);

  WiFiClient client;
  HTTPClient http;
  http.setReuse(false);
  http.setConnectTimeout(5000);
  http.setTimeout(10000);

  if (!http.begin(client, LOCAL_HOST, LOCAL_PORT, s->path)) {
    reject(sid, 502);
    return;
  }
  if (s->ctype[0]) http.addHeader("Content-Type", s->ctype);
  if (s->auth[0]) http.addHeader("Authorization", s->auth);
  if (s->cookie[0]) http.addHeader("Cookie", s->cookie);
  const char *keys[] = {"Content-Type", "Location"};
  http.collectHeaders(keys, 2);

  int code = http.sendRequest(s->method, s->body, s->bodyLen);
  if (code <= 0) {
    Serial.printf("[tunnel] local request failed: %s\n", HTTPClient::errorToString(code).c_str());
    reject(sid, 502);
    http.end();
    return;
  }

  // response head
  JsonDocument d;
  d["status"] = code;
  JsonObject h = d["headers"].to<JsonObject>();
  String ct = http.header("Content-Type");
  if (ct.length()) h["content-type"] = ct;
  String loc = http.header("Location");
  if (loc.length()) h["location"] = loc;
  int size = http.getSize();  // -1 when length is unknown or chunked
  if (size >= 0) h["content-length"] = String(size);

  char head[CHUNK];
  size_t hn = serializeJson(d, head, sizeof(head));
  sendFrame(T_RESP_HEAD, sid, (const uint8_t *)head, hn);

  // response body, streamed in small frames
  bool ok = true;
  if (!isHead && code != 204 && code != 304) {
    FrameSink sink;
    sink.sid = sid;
    int r = http.writeToStream(&sink);
    ok = sink.ok && r >= 0;
  }
  sendFrame(ok ? T_END : T_RST, sid, nullptr, 0);
  http.end();
}

static void processPending() {
  while (qCount > 0) {
    Slot *s = &slots[qPop()];
    if (!s->used) continue;
    if (!s->cancelled) runRequest(s);
    freeSlot(s);
    ws.loop();  // keep the link alive between queued requests
  }
}

// ---------------------------------------------------------------- task

static void tunnelTask(void *) {
#ifdef HAVE_ROOT_CA
  ws.beginSslWithCA(RELAY_HOST, RELAY_PORT, RELAY_PATH, ROOT_CA_PEM);
  Serial.println("[tunnel] TLS certificate verification: ON");
#else
  Serial.println("[tunnel] WARNING: TLS certificate is NOT verified (no root_ca.h).");
  Serial.println("[tunnel] Fine for a first test, add root_ca.h before real use.");
  ws.beginSSL(RELAY_HOST, RELAY_PORT, RELAY_PATH);
#endif
  ws.onEvent(onWsEvent);
  ws.setReconnectInterval(5000);
  ws.enableHeartbeat(15000, 3000, 2);

  for (;;) {
    ws.loop();
    processPending();
    vTaskDelay(pdMS_TO_TICKS(2));
  }
}

void tunnelStart() {
  xTaskCreate(tunnelTask, "tunnel", 16384, nullptr, 2, nullptr);
}
