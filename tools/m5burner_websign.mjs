// The web store's request signing (since 2026-12, every API call without it gets 403
// REQUEST_SIGNATURE_INVALID). Mirrors the store's own client (burner.m5stack.com, assets/http-*.js):
// a signing session from POST auth/request-security/session, then six X-WB-* headers on each
// request. The hash and the signature are computed by the store's own WASM
// (assets/request-security-*.wasm), found through its pages and loaded here, so nothing of the
// cryptography is written down in this file.
//
// What is signed, in this order, each part as a 4-byte big-endian length and its UTF-8 bytes:
// "1", "webburner", session id, METHOD, path, query (no "?"), content type (multipart/form-data,
// or the header's media type, or ""), the body's hash, the hash of the Authorization header,
// the language header, the X-Visitor-Id header, the server's time in ms, a random nonce.
// A multipart body's hash is over its fields sorted by name: name, "file" | "text", file name,
// file type, size, and the hash of the content, framed the same way.

const SITE = 'https://burner.m5stack.com';
const PROTOCOL = '1';
const CLIENT = 'webburner';
const enc = new TextEncoder();
const hex = (b) => Buffer.from(b).toString('hex');
const b64url = (b) => Buffer.from(b).toString('base64url');

function frame(parts) {
  const bytes = parts.map((p) => enc.encode(p));
  const out = new Uint8Array(bytes.reduce((n, b) => n + 4 + b.length, 0));
  const view = new DataView(out.buffer);
  let at = 0;
  for (const b of bytes) view.setUint32(at, b.length), out.set(b, at + 4), (at += 4 + b.length);
  return out;
}

async function text(url) {
  const response = await fetch(url);
  if (!response.ok) throw new Error(`${url}: HTTP ${response.status}`);
  return response.text();
}

// the store's WASM: its name is in the http chunk, which the main script imports
let engine;
function wasm() {
  engine ??= (async () => {
    const page = await text(SITE + '/');
    const main = page.match(/\/assets\/index-[\w-]+\.js/)?.[0];
    if (!main) throw new Error('the store page has no main script');
    const chunk = (await text(SITE + main)).match(/http-[\w-]+\.js/)?.[0] ?? page.match(/http-[\w-]+\.js/)?.[0];
    if (!chunk) throw new Error('the store has no http chunk: its client changed');
    const name = (await text(`${SITE}/assets/${chunk}`)).match(/\/assets\/request-security-[\w-]+\.wasm/)?.[0];
    if (!name) throw new Error('the store has no request-security WASM: its client changed');
    const response = await fetch(SITE + name);
    if (!response.ok) throw new Error(`${name}: HTTP ${response.status}`);
    const { instance } = await WebAssembly.instantiate(await response.arrayBuffer(), {});
    const x = instance.exports;
    for (const f of ['alloc', 'release', 'hash_new', 'hash_update', 'hash_finish', 'hash_drop', 'sign'])
      if (typeof x[f] !== 'function') throw new Error(`the request-security WASM has no ${f}: its client changed`);
    const put = (bytes, fn) => {
      const p = x.alloc(bytes.length);
      try {
        new Uint8Array(x.memory.buffer, p, bytes.length).set(bytes);
        return fn(p);
      } finally {
        x.release(p, bytes.length);
      }
    };
    return {
      hash(bytes) {
        const h = x.hash_new();
        let done = false;
        try {
          for (let i = 0; i < bytes.length; i += 1 << 20) {
            const piece = bytes.subarray(i, i + (1 << 20));
            put(piece, (p) => x.hash_update(h, p, piece.length));
          }
          return put(new Uint8Array(32), (p) => {
            x.hash_finish(h, p);
            done = true;
            return hex(new Uint8Array(x.memory.buffer, p, 32));
          });
        } finally {
          if (!done) x.hash_drop(h);
        }
      },
      sign(key, message) {
        return put(key, (k) =>
          put(message, (m) =>
            put(new Uint8Array(32), (o) => {
              x.sign(k, m, message.length, o);
              return b64url(new Uint8Array(x.memory.buffer, o, 32));
            }),
          ),
        );
      },
    };
  })();
  return engine;
}

let session;
const serverNow = (s) => Math.floor(s.serverTime + performance.now() - s.receivedAt);

async function signingSession(fresh) {
  if (!fresh && session && serverNow(session) < session.expiresAt - 30000) return session;
  const response = await fetch(`${SITE}/api/v1/auth/request-security/session`, {
    method: 'POST',
    headers: { Accept: 'application/json' },
  });
  const d = (await response.json().catch(() => ({})))?.data;
  if (!response.ok || !d || d.protocolVersion !== PROTOCOL || !/^[\w-]{22}$/.test(d.sessionId ?? '') || !/^[\w-]{43}$/.test(d.sessionKey ?? ''))
    throw new Error(`no signing session (HTTP ${response.status}): the store's client may have changed`);
  session = {
    id: d.sessionId,
    key: new Uint8Array(Buffer.from(d.sessionKey, 'base64url')),
    expiresAt: d.expiresAt,
    serverTime: d.serverTime,
    receivedAt: performance.now(),
  };
  return session;
}

const field = (s) => s.replace(/\r\n|\r|\n/g, '\r\n').replace(/\r/g, '%0D').replace(/\n/g, '%0A').replace(/"/g, '%22');

async function bodyHash(w, body) {
  if (body == null) return w.hash(new Uint8Array());
  if (typeof body === 'string') return w.hash(enc.encode(body));
  if (body instanceof Uint8Array) return w.hash(body);
  if (body instanceof FormData) {
    const fields = [...body.entries()].map(([name, value]) => ({ name: field(name), value }));
    fields.sort((a, b) => {
      const x = hex(enc.encode(a.name)), y = hex(enc.encode(b.name));
      return x < y ? -1 : x > y ? 1 : 0;
    });
    const parts = [];
    for (const { name, value } of fields) {
      const file = typeof value !== 'string';
      const data = file ? new Uint8Array(await value.arrayBuffer()) : enc.encode(value.replace(/\r\n|\r|\n/g, '\r\n'));
      parts.push(name, file ? 'file' : 'text', file ? field(value.name ?? 'blob') : '',
        file ? (value.type || 'application/octet-stream').toLowerCase() : '', String(data.length), w.hash(data));
    }
    return w.hash(frame(parts));
  }
  throw new Error('a signed request body must be a string, bytes or FormData');
}

// The X-WB-* headers for one request; headers are the ones it is sent with (plain object).
export async function signedHeaders(method, url, headers, body, fresh = false) {
  const w = await wasm();
  const s = await signingSession(fresh);
  const u = new URL(url);
  const get = (name) => Object.entries(headers).find(([k]) => k.toLowerCase() === name.toLowerCase())?.[1] ?? '';
  const type = body instanceof FormData ? 'multipart/form-data' : String(get('content-type')).split(';', 1)[0].trim().toLowerCase();
  const digest = await bodyHash(w, body);
  const time = String(serverNow(s));
  const nonce = b64url(crypto.getRandomValues(new Uint8Array(16)));
  const signature = w.sign(s.key, frame([PROTOCOL, CLIENT, s.id, method.toUpperCase(), u.pathname, u.search.slice(1), type, digest,
    w.hash(enc.encode(String(get('authorization')))), String(get('language')), String(get('x-visitor-id')), time, nonce]));
  return { 'X-WB-Version': PROTOCOL, 'X-WB-Session': s.id, 'X-WB-Time': time, 'X-WB-Nonce': nonce, 'X-WB-Body': digest, 'X-WB-Signature': signature };
}

// 403 codes after which the store's client takes a new session and tries once more
export const RETRY_CODES = ['REQUEST_SIGNING_SESSION_EXPIRED', 'REQUEST_TIMESTAMP_EXPIRED'];
