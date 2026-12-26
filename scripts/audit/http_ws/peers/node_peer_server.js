'use strict';
// Node 18+ peer for IOP-04: HTTP/1.1 (Range, chunked, keep-alive, 304) plus a
// hand-rolled WebSocket echo, so the audit exercises uvpp's client against a
// runtime that has nothing to do with uvpp.
const http = require('http');
const crypto = require('crypto');

const PORT = __PORT__;
const blob = Buffer.alloc(1024 * 1024, 0x41);
const EPOCH = 1700000000000;

function wsAccept(key) {
  return crypto.createHash('sha1')
    .update(key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11')
    .digest('base64');
}

function encodeFrame(payload) {
  const len = payload.length;
  let head;
  if (len < 126) {
    head = Buffer.from([0x82, len]);
  } else if (len < 65536) {
    head = Buffer.alloc(4);
    head[0] = 0x82;
    head[1] = 126;
    head.writeUInt16BE(len, 2);
  } else {
    head = Buffer.alloc(10);
    head[0] = 0x82;
    head[1] = 127;
    head.writeUInt32BE(0, 2);
    head.writeUInt32BE(len, 6);
  }
  return Buffer.concat([head, payload]);
}

const server = http.createServer((req, res) => {
  const url = new URL(req.url, 'http://x');
  if (url.pathname === '/data.bin') {
    const range = req.headers.range;
    if (range) {
      const m = /bytes=(\d+)-(\d*)/.exec(range);
      const start = parseInt(m[1], 10);
      const end = m[2] ? parseInt(m[2], 10) : blob.length - 1;
      res.writeHead(206, {
        'Content-Range': `bytes ${start}-${end}/${blob.length}`,
        'Content-Length': end - start + 1,
        'Content-Type': 'application/octet-stream',
        'Last-Modified': new Date(EPOCH).toUTCString(),
        ETag: '"node-blob"',
      });
      res.end(blob.subarray(start, end + 1));
      return;
    }
    const ims = req.headers['if-modified-since'];
    const inm = req.headers['if-none-match'];
    if ((inm && inm === '"node-blob"') || (ims && Date.parse(ims) >= EPOCH)) {
      res.writeHead(304, {
        ETag: '"node-blob"',
        'Last-Modified': new Date(EPOCH).toUTCString(),
      });
      res.end();
      return;
    }
    res.writeHead(200, {
      'Content-Length': blob.length,
      'Content-Type': 'application/octet-stream',
      'Last-Modified': new Date(EPOCH).toUTCString(),
      ETag: '"node-blob"',
    });
    res.end(blob);
    return;
  }
  if (url.pathname === '/chunked') {
    res.writeHead(200, { 'Content-Type': 'text/plain' });
    let i = 0;
    const tick = setInterval(() => {
      res.write('part-' + i + ';');
      if (++i >= 6) {
        clearInterval(tick);
        res.end();
      }
    }, 5);
    return;
  }
  if (url.pathname === '/') {
    res.writeHead(200, { 'Content-Type': 'text/plain' });
    res.end('node-ok');
    return;
  }
  res.writeHead(404);
  res.end();
});

server.on('upgrade', (req, socket) => {
  const key = req.headers['sec-websocket-key'];
  if (!key) {
    socket.destroy();
    return;
  }
  socket.write('HTTP/1.1 101 Switching Protocols\r\n' +
    'Upgrade: websocket\r\nConnection: Upgrade\r\n' +
    'Sec-WebSocket-Accept: ' + wsAccept(key) + '\r\n\r\n');
  let buffer = Buffer.alloc(0);
  socket.on('data', (chunk) => {
    buffer = Buffer.concat([buffer, chunk]);
    for (;;) {
      if (buffer.length < 2) return;
      const opcode = buffer[0] & 0x0f;
      let len = buffer[1] & 0x7f;
      let offset = 2;
      if (len === 126) {
        if (buffer.length < 4) return;
        len = buffer.readUInt16BE(2);
        offset = 4;
      } else if (len === 127) {
        if (buffer.length < 10) return;
        len = Number(buffer.readBigUInt64BE(2));
        offset = 10;
      }
      const masked = (buffer[1] & 0x80) !== 0;
      const maskLen = masked ? 4 : 0;
      if (buffer.length < offset + maskLen + len) return;
      const mask = masked ? buffer.subarray(offset, offset + 4) : null;
      const data = Buffer.from(buffer.subarray(offset + maskLen, offset + maskLen + len));
      if (mask) {
        for (let i = 0; i < data.length; i++) data[i] ^= mask[i % 4];
      }
      buffer = buffer.subarray(offset + maskLen + len);
      if (opcode === 0x8) {
        socket.end();
        return;
      }
      if (opcode === 0x9) {
        socket.write(Buffer.from([0x8a, 0x00]));
        continue;
      }
      socket.write(encodeFrame(data));
    }
  });
});

server.listen(PORT, '127.0.0.1', () => console.log('READY ' + PORT));
