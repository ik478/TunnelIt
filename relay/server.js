'use strict';

const http = require('http');
const crypto = require('crypto');
const { WebSocketServer } = require('ws');
const { T, MAX_DATA_CHUNK, encode, encodeJson, decode } = require('./protocol');

// ---------- config ----------
const PORT = process.env.PORT || 8080; // hosting platform sets PORT
const BASE_DOMAIN = (process.env.BASE_DOMAIN || 'localhost').toLowerCase();

// No domain yet? Set DEFAULT_DEVICE and every non-health request goes to that device.
const DEFAULT_DEVICE = process.env.DEFAULT_DEVICE || '';
// Optional visitor login in front of the tunnel, format "user:password".
const VISITOR_AUTH = process.env.VISITOR_AUTH || '';

let DEVICES;
try {
  DEVICES = JSON.parse(process.env.DEVICES || '{"device1":"dev-secret"}');
} catch (e) {
  console.error('DEVICES env var must be valid JSON, e.g. {"device1":"token"}');
  process.exit(1);
}

const REQUEST_TIMEOUT_MS = 30_000;
const MAX_STREAMS_PER_DEVICE = 4;
const HEARTBEAT_MS = 20_000;
const HIGH_WATER = 256 * 1024;

const tunnels = new Map(); // deviceId -> Tunnel

// ---------- helpers ----------
class Tunnel {
  constructor(id, ws) {
    this.id = id;
    this.ws = ws;
    this.streams = new Map(); // streamId -> stream
    this.nextId = 1;
  }
  send(frame) {
    if (this.ws.readyState === 1) this.ws.send(frame);
  }
  closeAll(code, msg) {
    for (const s of [...this.streams.values()]) s.fail(code, msg);
  }
}

function plain(res, code, msg) {
  if (res.headersSent) return res.destroy();
  res.writeHead(code, { 'content-type': 'text/plain' });
  res.end(msg + '\n');
}

function safeEqual(a, b) {
  const ha = crypto.createHash('sha256').update(String(a)).digest();
  const hb = crypto.createHash('sha256').update(String(b)).digest();
  return crypto.timingSafeEqual(ha, hb);
}

const HOP = new Set([
  'connection', 'keep-alive', 'transfer-encoding',
  'upgrade', 'proxy-connection', 'te', 'trailer',
]);

function cleanHeaders(h) {
  const out = {};
  for (const [k, v] of Object.entries(h)) if (!HOP.has(k)) out[k] = v;
  return out;
}

// ---------- subdomain routing ----------
function getSubdomain(req) {
  const host = (req.headers.host || '').split(':')[0].toLowerCase();
  const suffix = '.' + BASE_DOMAIN;
  if (!host.endsWith(suffix)) return null;
  const sub = host.slice(0, -suffix.length);
  return /^[a-z0-9-]{1,63}$/.test(sub) ? sub : null;
}

function visitorAllowed(req) {
  if (!VISITOR_AUTH) return true;
  const h = req.headers.authorization || '';
  if (!h.startsWith('Basic ')) return false;
  return safeEqual(Buffer.from(h.slice(6), 'base64').toString(), VISITOR_AUTH);
}

const server = http.createServer((req, res) => {
  if (req.url === '/healthz') return plain(res, 200, 'ok');

  const deviceId = getSubdomain(req) || DEFAULT_DEVICE;
  if (!deviceId) return plain(res, 404, 'Not found');

  if (!visitorAllowed(req)) {
    res.writeHead(401, { 'www-authenticate': 'Basic realm="tunnel"' });
    return res.end();
  }
  handleVisitor(req, res, deviceId);
});

// ---------- visitor -> device ----------
function handleVisitor(req, res, deviceId) {
  const tunnel = tunnels.get(deviceId);
  if (!tunnel) return plain(res, 502, 'Tunnel offline');
  if (tunnel.streams.size >= MAX_STREAMS_PER_DEVICE) {
    return plain(res, 503, 'Device busy');
  }

  const sid = tunnel.nextId++;
  const stream = {
    res,
    done: false,
    timer: null,
    arm() { // (re)start the inactivity timer
      clearTimeout(this.timer);
      this.timer = setTimeout(() => {
        tunnel.send(encode(T.RST, sid));
        this.fail(504, 'Device timeout');
      }, REQUEST_TIMEOUT_MS);
    },
    finish() {
      this.done = true;
      clearTimeout(this.timer);
      tunnel.streams.delete(sid);
    },
    fail(code, msg) {
      if (this.done) return;
      this.finish();
      plain(res, code, msg);
    },
  };
  tunnel.streams.set(sid, stream);
  stream.arm();

  // visitor went away early: tell the device to stop
  res.on('close', () => {
    if (!stream.done) {
      tunnel.send(encode(T.RST, sid));
      stream.finish();
    }
  });

  tunnel.send(encodeJson(T.REQ_HEAD, sid, {
    method: req.method,
    path: req.url,
    headers: cleanHeaders(req.headers),
  }));

  req.on('data', (chunk) => {
    for (let o = 0; o < chunk.length; o += MAX_DATA_CHUNK) {
      tunnel.send(encode(T.DATA, sid, chunk.subarray(o, o + MAX_DATA_CHUNK)));
    }
    // backpressure: stop reading the visitor if the device link is backed up
    if (tunnel.ws.bufferedAmount > HIGH_WATER) {
      req.pause();
      const t = setInterval(() => {
        if (tunnel.ws.bufferedAmount < HIGH_WATER / 2 || stream.done) {
          clearInterval(t);
          req.resume();
        }
      }, 20);
    }
  });
  req.on('end', () => tunnel.send(encode(T.END, sid)));
}

// ---------- device -> visitor ----------
function onFrame(tunnel, f) {
  const s = tunnel.streams.get(f.streamId);
  if (!s) return; // stale frame for a finished stream, ignore
  s.arm();

  switch (f.type) {
    case T.RESP_HEAD: {
      let h;
      try { h = JSON.parse(f.payload.toString()); } catch { return s.fail(502, 'Bad response head'); }
      if (!h || !Number.isInteger(h.status) || h.status < 100 || h.status > 599) {
        return s.fail(502, 'Bad status');
      }
      s.res.writeHead(h.status, cleanHeaders(h.headers || {}));
      break;
    }
    case T.DATA:
      if (!s.res.headersSent) return s.fail(502, 'DATA before head');
      s.res.write(f.payload);
      break;
    case T.END:
      if (!s.res.headersSent) return s.fail(502, 'END before head');
      s.finish();
      s.res.end();
      break;
    case T.RST:
      s.fail(502, 'Device reset the stream');
      break;
  }
}

// ---------- device WebSocket ----------
const wss = new WebSocketServer({ noServer: true, maxPayload: 64 * 1024 });

server.on('upgrade', (req, socket, head) => {
  const path = new URL(req.url, 'http://x').pathname;
  if (path !== '/tunnel') return socket.destroy();
  wss.handleUpgrade(req, socket, head, (ws) => wss.emit('connection', ws, req));
});

wss.on('connection', (ws) => {
  let tunnel = null;
  ws.isAlive = true;
  ws.on('pong', () => { ws.isAlive = true; });
  ws.on('error', () => {});

  const helloTimer = setTimeout(() => ws.close(4001, 'hello timeout'), 10_000);

  ws.on('message', (data, isBinary) => {
    if (!isBinary) return ws.close(4002, 'binary only');
    const f = decode(data);
    if (!f) return ws.close(4002, 'bad frame');

    if (!tunnel) { // first frame must be HELLO
      if (f.type !== T.HELLO) return ws.close(4003, 'expected hello');
      let hello;
      try { hello = JSON.parse(f.payload.toString()); } catch { return ws.close(4003, 'bad hello'); }
      if (!hello || typeof hello.id !== 'string') return ws.close(4003, 'bad hello');

      const expected = Object.hasOwn(DEVICES, hello.id) ? DEVICES[hello.id] : null;
      if (!expected || !safeEqual(hello.token, expected)) {
        return ws.close(4401, 'unauthorized');
      }

      const old = tunnels.get(hello.id);
      if (old) { // same device reconnecting: replace the stale link
        old.closeAll(502, 'Tunnel replaced');
        old.ws.close(4004, 'replaced');
      }

      tunnel = new Tunnel(hello.id, ws);
      tunnels.set(hello.id, tunnel);
      clearTimeout(helloTimer);
      ws.send(encodeJson(T.HELLO_OK, 0, { host: `${hello.id}.${BASE_DOMAIN}` }));
      console.log(`[tunnel] ${hello.id} connected`);
      return;
    }
    onFrame(tunnel, f);
  });

  ws.on('close', () => {
    clearTimeout(helloTimer);
    if (!tunnel) return;
    tunnel.closeAll(502, 'Tunnel closed');
    if (tunnels.get(tunnel.id) === tunnel) tunnels.delete(tunnel.id);
    console.log(`[tunnel] ${tunnel.id} disconnected`);
  });
});

// heartbeat: drop connections that stop answering pings
setInterval(() => {
  for (const ws of wss.clients) {
    if (!ws.isAlive) { ws.terminate(); continue; }
    ws.isAlive = false;
    ws.ping();
  }
}, HEARTBEAT_MS);

// ---------- start ----------
server.listen(PORT, '0.0.0.0', () => {
  console.log(`relay listening on ${PORT}, base domain ${BASE_DOMAIN}`);
});

process.on('SIGTERM', () => { // Render sends this on redeploy
  for (const ws of wss.clients) ws.close(1001, 'server restarting');
  server.close(() => process.exit(0));
  setTimeout(() => process.exit(0), 5000).unref();
});
