// Node runtime for the relay: node:sqlite storage, HTTP server, queue timer.
// Logic lives in relay-core.mjs (shared with the Cloudflare Worker).
import { DatabaseSync } from 'node:sqlite';
import { createServer } from 'node:http';
import { chmodSync, mkdirSync, readFileSync, statSync } from 'node:fs';
import { dirname, resolve } from 'node:path';
import { pathToFileURL } from 'node:url';
import { sendNotification } from './apns.mjs';
import { parseServiceAccount } from './fcm-core.mjs';
import { Relay as CoreRelay, apnsDelivery as coreDelivery, fcmDelivery as coreFcmDelivery } from './relay-core.mjs';
import { bodyLimit } from './body-limits.mjs';
import { rateLimitError, rateLimitData, rateLimitHeaders } from './rate-limit.mjs';

const fail = (status, code) => { throw Object.assign(new Error(code), { status, code }); };

export function nodeDatabase(path) {
  if (path !== ':memory:') mkdirSync(dirname(resolve(path)), { recursive: true, mode: 0o700 });
  const db = new DatabaseSync(path);
  if (path !== ':memory:') chmodSync(path, 0o600);
  db.exec(`PRAGMA journal_mode=WAL; PRAGMA busy_timeout=5000;
    PRAGMA max_page_count=16384; PRAGMA journal_size_limit=4194304;`);
  return {
    exec: sql => db.exec(sql),
    prepare: sql => db.prepare(sql),
    columns: table => db.prepare(`PRAGMA table_info(${table})`).all().map(column => column.name),
    transaction(fn) {
      db.exec('BEGIN IMMEDIATE');
      try { const result = fn(); db.exec('COMMIT'); return result; }
      catch (error) { db.exec('ROLLBACK'); throw error; }
    },
    close: () => db.close(),
  };
}

export class Relay extends CoreRelay {
  constructor({ path, db, ...options }) { super({ ...options, db: db ?? nodeDatabase(path) }); }
}

export function apnsDelivery(config, send = sendNotification, now = Date.now) {
  return coreDelivery(config, send, now);
}

export function fcmDelivery(serviceAccount, options) {
  return coreFcmDelivery(serviceAccount, options);
}

// Optional FCM credentials for Node deployments: either a 0600-private file
// (SHINPHONY_FCM_CONFIG) or inline JSON (FCM_SERVICE_ACCOUNT_JSON).
export function loadFcmServiceAccount(env = process.env) {
  const fcmConfigPath = env.SHINPHONY_FCM_CONFIG;
  if (fcmConfigPath) {
    if (statSync(fcmConfigPath).mode & 0o077) throw new Error('Credential files must be private (0600)');
    return parseServiceAccount(readFileSync(fcmConfigPath, 'utf8'));
  }
  const fcmJson = env.FCM_SERVICE_ACCOUNT_JSON;
  if (fcmJson) return parseServiceAccount(fcmJson);
  return undefined;
}

export function httpServer(relay, onQueued = () => {}) {
  let window = 0, requests = 0;
  return createServer({ requestTimeout: 10000, headersTimeout: 10000, maxHeaderSize: 8192 }, async (req, res) => {
    const reply = (code, data, headers = {}) => {
      res.writeHead(code, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store', 'Connection': 'close', ...headers });
      res.end(JSON.stringify(data));
    };
    const rateLimited = error => {
      const data = rateLimitData(error);
      reply(429, data, rateLimitHeaders(data));
    };
    // Global fixed-size guard; never allocate a per-attacker/IP map.
    const now = Date.now();
    const minute = Math.floor(now / 60000);
    if (minute !== window) { window = minute; requests = 0; }
    if (++requests > 600) { rateLimited(rateLimitError('busy', { now, resetsAt: (minute + 1) * 60000 })); req.resume(); return; }
    let size = 0, chunks = [];
    try {
      for await (const chunk of req) {
        size += chunk.length;
        const limit = bodyLimit(req.url);
        if (size > limit) { reply(413, { error: 'body_too_large' }); req.resume(); return; }
        chunks.push(chunk);
      }
      const raw = Buffer.concat(chunks).toString('utf8');
      let body = {};
      try { if (raw) body = JSON.parse(raw); } catch { fail(400, 'invalid_json'); }
      const authorization = req.headers.authorization;
      const auth = authorization?.startsWith('Bearer ') ? authorization.slice(7) : undefined;
      const result = await relay.handle(req.method, req.url, auth, body);
      if (req.url === '/v1/events' && !result.duplicate) onQueued();
      reply(req.url === '/v1/events' ? 202 : 200, result);
    } catch (error) {
      // No exception details, tokens, payloads or access logs.
      if (res.headersSent) return;
      if (error.status === 429) rateLimited(error);
      else reply(error.status ?? 500, { error: error.code ?? 'internal_error', ...(error.reason ? { reason: error.reason } : {}) });
    }
  });
}

// One process / one queue consumer. No idle polling; wake on enqueue or next retry.
export function queueScheduler(relay) {
  let timer, scheduledDue = Infinity, stopped = false, running = false;
  const wake = () => {
    if (stopped || running) return;
    const next = relay.get("SELECT min(due) due FROM events WHERE state='queued'");
    if (next?.due == null) return;
    const delay = Math.max(1000, Math.min(300000, next.due - relay.now()));
    const due = relay.now() + delay;
    // New events preempt distant retries without postponing an existing earlier wake.
    if (timer && scheduledDue <= due) return;
    clearTimeout(timer);
    scheduledDue = due;
    timer = setTimeout(run, delay);
  };
  const run = async () => {
    timer = undefined;
    scheduledDue = Infinity;
    running = true;
    try { await relay.tick(); }
    catch { process.stderr.write('relay tick failed\n'); }
    finally { running = false; wake(); }
  };
  return { wake, stop: () => { stopped = true; clearTimeout(timer); } };
}

if (process.argv[1] && import.meta.url === pathToFileURL(resolve(process.argv[1])).href) {
  process.umask(0o077);
  const db = process.env.SHINPHONY_PUSH_DB;
  if (!db) throw new Error('SHINPHONY_PUSH_DB required (dedicated private directory)');
  const configPath = process.env.SHINPHONY_APNS_CONFIG;
  if (!configPath) throw new Error('SHINPHONY_APNS_CONFIG required');
  for (const path of [configPath, JSON.parse(readFileSync(configPath, 'utf8')).privateKeyPath]) {
    if (statSync(path).mode & 0o077) throw new Error('Credential files must be private (0600)');
  }
  const config = JSON.parse(readFileSync(configPath, 'utf8'));
  config.privateKey = readFileSync(config.privateKeyPath);
  const fcmServiceAccount = loadFcmServiceAccount(process.env);
  const deliverFcm = fcmServiceAccount ? fcmDelivery(fcmServiceAccount) : undefined;
  const relay = new Relay({ path: db, environment: config.environment, deliver: apnsDelivery(config), deliverFcm });
  if (process.argv.includes('--invite')) {
    // Explicit admin-only command, output is a one-time secret. Never log in service mode.
    process.stdout.write(JSON.stringify(relay.invite()) + '\n'); relay.close();
  } else {
    const scheduler = queueScheduler(relay);
    const server = httpServer(relay, scheduler.wake);
    server.maxConnections = 64;
    server.listen(Number(process.env.PORT ?? 8797), '127.0.0.1');
    scheduler.wake();
    const stop = () => { scheduler.stop(); server.close(() => {
      const finish = setInterval(() => { if (!relay.busy) { clearInterval(finish); relay.close(); } }, 50);
    }); };
    process.once('SIGTERM', stop); process.once('SIGINT', stop);
  }
}
