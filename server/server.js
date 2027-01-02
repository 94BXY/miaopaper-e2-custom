'use strict';

/* 喵喵机 E2 网页工具后端：静态文件 + 联机象棋/五子棋房间（内存态，纯 Node 内置模块）。 */
const http = require('http');
const fs = require('fs');
const path = require('path');
const crypto = require('crypto');

const PORT = parseInt(process.env.PORT || '8000', 10);
const ROOT = __dirname;
const PUBLIC = path.join(ROOT, 'public');
const ROOM_TTL = 2 * 3600 * 1000;

const rooms = new Map();

function newCode() {
  const A = 'ABCDEFGHJKLMNPQRSTUVWXYZ23456789';
  let s = '';
  for (let i = 0; i < 6; i++) s += A[crypto.randomInt(A.length)];
  return rooms.has(s) ? newCode() : s;
}

function touch(room, role) {
  if (role === 'red' || role === 'black') room.seen[role] = Date.now();
}

function roomState(room) {
  const now = Date.now();
  const turn = (room.moves.length % 2 === 0) ? 'red' : 'black';
  return {
    room: room.code,
    game: room.game,
    seq: room.seq,
    moves: room.moves,
    turn,
    online: {
      red: now - room.seen.red < 9000,
      black: now - room.seen.black < 9000,
    },
  };
}

function cleanup() {
  const now = Date.now();
  for (const [k, r] of rooms) {
    if (now - r.created > ROOM_TTL) rooms.delete(k);
  }
}

function json(res, code, obj) {
  const body = Buffer.from(JSON.stringify(obj));
  res.writeHead(code, {
    'Content-Type': 'application/json; charset=utf-8',
    'Content-Length': body.length,
    'Cache-Control': 'no-store',
  });
  res.end(body);
}

function readJson(req, cb) {
  let size = 0;
  const chunks = [];
  req.on('data', (c) => {
    size += c.length;
    if (size > 65536) { req.destroy(); return; }
    chunks.push(c);
  });
  req.on('end', () => {
    if (chunks.length === 0) return cb({});
    try { cb(JSON.parse(Buffer.concat(chunks).toString('utf8'))); }
    catch (e) { cb(null); }
  });
  req.on('error', () => cb(null));
}

const MIME = {
  '.html': 'text/html; charset=utf-8',
  '.js': 'application/javascript; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.json': 'application/json; charset=utf-8',
  '.bin': 'application/octet-stream',
  '.apk': 'application/vnd.android.package-archive',
  '.png': 'image/png',
  '.svg': 'image/svg+xml',
  '.ico': 'image/x-icon',
};

function serveStatic(req, res, pathname) {
  let p = pathname;
  if (p === '/') p = '/index.html';
  let decoded;
  try { decoded = decodeURIComponent(p); } catch (e) { res.writeHead(400); res.end('bad path'); return; }
  if (decoded.includes('\0')) { res.writeHead(400); res.end('bad path'); return; }
  const fp = path.normalize(path.join(PUBLIC, decoded));
  if (fp !== PUBLIC && !fp.startsWith(PUBLIC + path.sep)) {
    res.writeHead(403); res.end('forbidden'); return;
  }
  fs.stat(fp, (err, st) => {
    if (err || !st.isFile()) {
      res.writeHead(404, { 'Content-Type': 'text/plain; charset=utf-8' });
      res.end('not found');
      return;
    }
    const ext = path.extname(fp).toLowerCase();
    res.writeHead(200, {
      'Content-Type': MIME[ext] || 'application/octet-stream',
      'Content-Length': st.size,
      'Cache-Control': ext === '.html' ? 'no-store' : 'no-cache',
    });
    fs.createReadStream(fp).pipe(res);
  });
}

function handleApi(req, res, url) {
  const pathname = url.pathname;
  if (req.method === 'POST' && pathname === '/api/quick') {
    return readJson(req, (body) => {
      if (!body) return json(res, 400, { error: 'bad_json' });
      cleanup();
      const game = body.game === 'gomoku' ? 'gomoku' : (body.game === 'go' ? 'go' : 'xiangqi');
      for (const room of rooms.values()) {
        if (room.waiting && room.game === game && Date.now() - room.created < 120000) {
          room.waiting = false;
          touch(room, 'black');
          return json(res, 200, { room: room.code, role: 'black', game, matched: true });
        }
      }
      const code = newCode();
      const room = {
        code, game, moves: [], seq: 0,
        created: Date.now(), waiting: true,
        seen: { red: Date.now(), black: 0 },
      };
      rooms.set(code, room);
      return json(res, 200, { room: code, role: 'red', game, matched: false });
    });
  }
  if (req.method === 'POST' && pathname === '/api/create') {
    return readJson(req, (body) => {
      if (!body) return json(res, 400, { error: 'bad_json' });
      cleanup();
      const game = body.game === 'gomoku' ? 'gomoku' : (body.game === 'go' ? 'go' : 'xiangqi');
      const code = newCode();
      const room = {
        code, game, moves: [], seq: 0,
        created: Date.now(),
        seen: { red: Date.now(), black: 0 },
      };
      rooms.set(code, room);
      return json(res, 200, { room: code, role: 'red', game });
    });
  }
  if (req.method === 'POST' && pathname === '/api/join') {
    return readJson(req, (body) => {
      if (!body) return json(res, 400, { error: 'bad_json' });
      const code = String(body.room || '').trim().toUpperCase();
      const room = rooms.get(code);
      if (!room) return json(res, 404, { error: 'room_not_found' });
      touch(room, 'black');
      return json(res, 200, { room: code, role: 'black', game: room.game });
    });
  }
  if (req.method === 'GET' && pathname === '/api/state') {
    const code = String(url.searchParams.get('room') || '').trim().toUpperCase();
    const role = url.searchParams.get('role');
    const room = rooms.get(code);
    if (!room) return json(res, 404, { error: 'room_not_found' });
    touch(room, role);
    return json(res, 200, roomState(room));
  }
  if (req.method === 'POST' && pathname === '/api/move') {
    return readJson(req, (body) => {
      if (!body) return json(res, 400, { error: 'bad_json' });
      const code = String(body.room || '').trim().toUpperCase();
      const role = body.role;
      const room = rooms.get(code);
      if (!room) return json(res, 404, { error: 'room_not_found' });
      if (role !== 'red' && role !== 'black') return json(res, 400, { error: 'bad_role' });
      const turn = (room.moves.length % 2 === 0) ? 'red' : 'black';
      if (role !== turn) return json(res, 409, { error: 'not_your_turn', turn });
      const from = Number(body.from), to = Number(body.to);
      const max = room.game === 'gomoku' ? 225 : (room.game === 'go' ? 81 : 90);
      if (!Number.isInteger(from) || !Number.isInteger(to) ||
          from < 0 || to < 0 || from >= max || to >= max) {
        return json(res, 400, { error: 'bad_move' });
      }
      room.moves.push({ from, to });
      room.seq++;
      touch(room, role);
      return json(res, 200, { ok: true, seq: room.seq, moves: room.moves });
    });
  }
  if (req.method === 'POST' && pathname === '/api/restart') {
    return readJson(req, (body) => {
      if (!body) return json(res, 400, { error: 'bad_json' });
      const code = String(body.room || '').trim().toUpperCase();
      const room = rooms.get(code);
      if (!room) return json(res, 404, { error: 'room_not_found' });
      room.moves = [];
      room.seq++;
      touch(room, body.role);
      return json(res, 200, { ok: true, seq: room.seq });
    });
  }
  return json(res, 404, { error: 'not_found' });
}

const server = http.createServer((req, res) => {
  let url;
  try { url = new URL(req.url, 'http://localhost'); }
  catch (e) { res.writeHead(400); res.end('bad url'); return; }
  if (url.pathname.startsWith('/api/')) {
    try { return handleApi(req, res, url); }
    catch (e) { return json(res, 500, { error: 'server_error' }); }
  }
  if (req.method !== 'GET' && req.method !== 'HEAD') {
    res.writeHead(405); res.end('method not allowed'); return;
  }
  serveStatic(req, res, url.pathname);
});

server.listen(PORT, '0.0.0.0', () => {
  console.log(`miaopaper web server listening on 0.0.0.0:${PORT}`);
});
