'use strict';
const WebSocket = require('ws');
const { T, encode, encodeJson, decode } = require('../protocol');

const ws = new WebSocket(process.env.RELAY_URL || 'ws://localhost:8080/tunnel');
const reqs = new Map();

ws.on('open', () => {
  ws.send(encodeJson(T.HELLO, 0, { v: 1, id: process.env.DEVICE_ID || 'device1', token: process.env.DEVICE_TOKEN || 'dev-secret' }));
});

ws.on('message', (data) => {
  const f = decode(data);
  if (!f) return;
  switch (f.type) {
    case T.HELLO_OK:
      console.log('registered:', JSON.parse(f.payload));
      break;
    case T.REQ_HEAD:
      reqs.set(f.streamId, { head: JSON.parse(f.payload), body: [] });
      break;
    case T.DATA:
      reqs.get(f.streamId)?.body.push(f.payload);
      break;
    case T.END: {
      const r = reqs.get(f.streamId);
      if (!r) break;
      reqs.delete(f.streamId);
      respond(f.streamId, r);
      break;
    }
    case T.RST:
      reqs.delete(f.streamId);
      break;
  }
});

function respond(sid, r) {
  const body = Buffer.from(JSON.stringify({
    from: 'fake device',
    method: r.head.method,
    path: r.head.path,
    bodyBytes: Buffer.concat(r.body).length,
  }));
  ws.send(encodeJson(T.RESP_HEAD, sid, {
    status: 200,
    headers: { 'content-type': 'application/json', 'content-length': String(body.length) },
  }));
  ws.send(encode(T.DATA, sid, body));
  ws.send(encode(T.END, sid));
}

ws.on('error', (err) => {
  console.error('connection error:', err.message || err.code);
  process.exit(1);
});

ws.on('close', (code, reason) => {
  console.log('closed', code, reason.toString());
  process.exit(1);
});
