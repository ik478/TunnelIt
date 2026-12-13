'use strict';

const T = Object.freeze({
  HELLO: 1,
  HELLO_OK: 2,
  REQ_HEAD: 3,
  RESP_HEAD: 4,
  DATA: 5,
  END: 6,
  RST: 7,
});

const HEADER = 5;
const MAX_DATA_CHUNK = 4096; // small on purpose, the ESP32 has little RAM

function encode(type, streamId, payload = Buffer.alloc(0)) {
  const buf = Buffer.allocUnsafe(HEADER + payload.length);
  buf.writeUInt8(type, 0);
  buf.writeUInt32BE(streamId, 1);
  payload.copy(buf, HEADER);
  return buf;
}

function encodeJson(type, streamId, obj) {
  return encode(type, streamId, Buffer.from(JSON.stringify(obj)));
}

function decode(buf) {
  if (!Buffer.isBuffer(buf) || buf.length < HEADER) return null;
  return {
    type: buf.readUInt8(0),
    streamId: buf.readUInt32BE(1),
    payload: buf.subarray(HEADER),
  };
}

module.exports = { T, MAX_DATA_CHUNK, encode, encodeJson, decode };
