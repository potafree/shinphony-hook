// Relay logic shared by the Node server (relay.mjs) and the Cloudflare Worker
// (worker/). No filesystem, HTTP server or SQLite driver here.
import { createHash, randomBytes } from 'node:crypto';
import { rateLimitError } from './rate-limit.mjs';
import { createSshPairingTable, handleSshPairing } from './ssh-pairing.mjs';
import { BUNDLES, DEFAULT_BUNDLE, notificationRequest, providerToken } from './apns-core.mjs';
import { TRANSPORTS, DEFAULT_TRANSPORT, validFcmToken, createFcmClient, fcmAssertionJwt } from './fcm-core.mjs';
import { taskContext } from './task-context.mjs';
import { agentDetails, detailFields, e2ePayload, activityCounts } from './agent-event.mjs';
import { AT_SKEW_MS, createActivityTable, handleActivity, liveActivityRequest, startActivityRequest, maybeAutoStart, recordSession, showOnActivity, aggregate, RUNNING_TTL, scheduleActivityUpdate, lastActivityContent, rememberActivityPush } from './live-activity.mjs';

const hash = value => createHash('sha256').update(value).digest('hex');
const secret = () => randomBytes(32).toString('base64url');
const validId = value => typeof value === 'string' && /^[A-Za-z0-9_-]{1,64}$/.test(value);
const validToken = value => typeof value === 'string' && /^[a-f0-9]{64,512}$/i.test(value) && value.length % 2 === 0;
// `reason` is optional and only names the field that failed (trace-v1.md); a
// client that predates it reads `error` alone.
const fail = (status, code, reason) => { if (status === 429) throw rateLimitError(code); throw Object.assign(new Error(code), { status, code, ...(reason ? { reason } : {}) }); };
// A sealed inventory blob: shape only, never opened. Same envelope the Hook
// produces for private notifications (X25519 + ChaCha20-Poly1305, base64url).
const inventoryBlobLimit = 24576;
const dayMs = 86_400_000;
const validEnvelope = value => !!value && typeof value === 'object' && !Array.isArray(value) &&
  Object.keys(value).length === 4 && value.v === 1 &&
  typeof value.epk === 'string' && /^[A-Za-z0-9_-]{43}$/.test(value.epk) &&
  typeof value.n === 'string' && /^[A-Za-z0-9_-]{16}$/.test(value.n) &&
  typeof value.ct === 'string' && /^[A-Za-z0-9_-]+$/.test(value.ct);
const validHostRef = value => typeof value === 'string' && /^[A-Za-z0-9_-]{22}$/.test(value);
function fields(body, names) {
  if (!body || typeof body !== 'object' || Array.isArray(body)) fail(400, 'invalid_fields');
  const unknown = Object.keys(body).find(key => !names.includes(key));
  if (unknown !== undefined) fail(400, 'invalid_fields', /^[A-Za-z0-9_]{1,40}$/.test(unknown) ? `fields.${unknown}` : undefined);
}

export class Relay {
  // `db`: { exec(sql), prepare(sql) -> { get, all, run }, transaction(fn), close() }.
  // Node uses node:sqlite (relay.mjs); the Cloudflare Worker uses a Durable
  // Object's SQLite (worker/). Schema and logic are shared.
  // `log(event, fields)`: optional; reason codes only (auto-start decisions).
  // `spikeTopic`: whether the second app bundle (BUNDLES[1]) may register and
  // receive pushes. Off: its registrations are refused and nothing is sent.
  constructor({ db, now = Date.now, deliver, deliverFcm, environment = 'sandbox', log, spikeTopic = true,
    freeDailyLimit = 50, freeHourlyLimit = 60, freeMinuteLimit = 10, freeInventoryMinIntervalMs = 60_000 }) {
    if (!['sandbox', 'production'].includes(environment)) throw new Error('Invalid environment');
    if (!db) throw new Error('Database adapter required');
    this.now = now;
    this.deliver = deliver;
    this.deliverFcm = deliverFcm;
    this.log = log;
    this.environment = environment;
    this.spikeTopic = spikeTopic !== false;
    this.db = db;
    this.freeDailyLimit = freeDailyLimit;
    this.freeHourlyLimit = freeHourlyLimit;
    this.freeMinuteLimit = freeMinuteLimit;
    this.freeInventoryMinIntervalMs = freeInventoryMinIntervalMs;
    this.db.exec(`CREATE TABLE IF NOT EXISTS invites (key TEXT PRIMARY KEY, expires INTEGER);
      CREATE TABLE IF NOT EXISTS devices (
        id TEXT PRIMARY KEY, owner TEXT UNIQUE, token TEXT, active INTEGER, environment TEXT);
      CREATE TABLE IF NOT EXISTS pairs (
        code TEXT PRIMARY KEY, device TEXT, host TEXT, expires INTEGER);
      CREATE TABLE IF NOT EXISTS hosts (
        key TEXT PRIMARY KEY, device TEXT, host TEXT, active INTEGER,
        UNIQUE(device, host));
      CREATE TABLE IF NOT EXISTS events (
        host_key TEXT, event_id TEXT, device TEXT, host TEXT, status TEXT,
        created INTEGER, expires INTEGER, due INTEGER, attempts INTEGER,
        state TEXT, PRIMARY KEY(host_key, event_id));
      CREATE INDEX IF NOT EXISTS events_due ON events(state, due);
      CREATE INDEX IF NOT EXISTS events_device_time ON events(device, created);
      CREATE INDEX IF NOT EXISTS events_created ON events(created);
      CREATE INDEX IF NOT EXISTS events_host_time ON events(host_key, created);
      CREATE TABLE IF NOT EXISTS free_usage (
        device TEXT PRIMARY KEY, day INTEGER NOT NULL, count INTEGER NOT NULL
      ) WITHOUT ROWID;
      CREATE TABLE IF NOT EXISTS inventories (
        host_key TEXT PRIMARY KEY, device TEXT, host TEXT, host_ref TEXT,
        received INTEGER, envelope TEXT);
      CREATE INDEX IF NOT EXISTS inventories_device_time ON inventories(device, received);`);
    const columns = this.db.columns('events');
    for (const [name, type] of [['apns_status', 'INTEGER'], ['apns_reason', 'TEXT'], ['context_json', 'TEXT'], ['details_json', 'TEXT'], ['live_only', 'INTEGER'], ['start_json', 'TEXT'], ['e2e_json', 'TEXT'], ['route_json', 'TEXT'], ['host_ref', 'TEXT'], ['live_lines', 'INTEGER'], ['counts_json', 'TEXT'], ['source_event_id', 'TEXT'], ['urgent', 'INTEGER']]) {
      if (!columns.includes(name)) this.db.exec(`ALTER TABLE events ADD COLUMN ${name} ${type}`);
    }
    this.db.exec("CREATE INDEX IF NOT EXISTS events_live_pending ON events(device,host) WHERE state='queued' AND live_only=3");
    // The app bundle (APNs topic) per device. Rows from before keep the default.
    const deviceColumns = this.db.columns('devices');
    if (!deviceColumns.includes('bundle')) {
      this.db.exec(`ALTER TABLE devices ADD COLUMN bundle TEXT NOT NULL DEFAULT '${DEFAULT_BUNDLE}'`);
    }
    // Push transport per device ('apns' or 'fcm'). Existing iOS rows default to 'apns'.
    if (!deviceColumns.includes('transport')) {
      this.db.exec(`ALTER TABLE devices ADD COLUMN transport TEXT NOT NULL DEFAULT '${DEFAULT_TRANSPORT}'`);
    }
    this.lastClean = -Infinity;
    this.lastFreeUsageCleanDay = -Infinity;
    createActivityTable(this);
    createSshPairingTable(this);
  }
  close() { this.db.close(); }
  // A registration's bundle: absent means the default; anything else must be a
  // known bundle that is switched on.
  bundle(value) {
    if (value === undefined) return DEFAULT_BUNDLE;
    if (!BUNDLES.includes(value) || !this.bundleEnabled(value)) fail(400, 'invalid_bundle', 'fields.bundle');
    return value;
  }
  bundleEnabled(bundle) { return bundle === DEFAULT_BUNDLE || (bundle === BUNDLES[1] && this.spikeTopic); }
  transport(value) {
    if (value === undefined) return DEFAULT_TRANSPORT;
    if (!TRANSPORTS.includes(value)) fail(400, 'invalid_transport', 'fields.transport');
    return value;
  }
  get(sql, ...args) { return this.db.prepare(sql).get(...args); }
  run(sql, ...args) { return this.db.prepare(sql).run(...args); }
  clean(force = false) {
    const now = this.now();
    if (!force && now - this.lastClean < 60000) return;
    this.lastClean = now;
    this.run('DELETE FROM ssh_pair_sessions WHERE expires <= ?', now);
    this.run('DELETE FROM invites WHERE expires <= ?', now);
    this.run('DELETE FROM pairs WHERE expires <= ?', now);
    this.run('DELETE FROM live_activities WHERE expires <= ?', now);
    this.run("UPDATE events SET state='expired', context_json=NULL, details_json=NULL, start_json=NULL, e2e_json=NULL, route_json=NULL WHERE state='queued' AND expires <= ?", now);
    this.run('DELETE FROM events WHERE created < ?', now - 7200000);
    this.run('DELETE FROM inventories WHERE received <= ?', now - 86400000);
    this.run('DELETE FROM session_states WHERE updated < ?', now - RUNNING_TTL * 3);
    const day = Math.floor(now / dayMs);
    if (this.lastFreeUsageCleanDay !== day) {
      if (this.db.pruneFreeUsage) this.db.pruneFreeUsage(day);
      else this.run('DELETE FROM free_usage WHERE day < ?', day - 1);
      this.lastFreeUsageCleanDay = day;
    }
  }
  invite() {
    this.clean();
    if (this.get('SELECT count(*) n FROM invites').n >= 100) fail(429, 'invite_capacity');
    const invite = secret();
    this.run('INSERT INTO invites VALUES (?, ?)', hash(invite), this.now() + 3600000);
    return { invite, expiresIn: 3600 };
  }
  // Inventory relay (design: ShinphonyApp docs/design/agent_first_layout_
  // 20261115.md §1, §4): the daemon publishes one sealed blob per private
  // pairing, the phone reads them without an SSH connection. The relay never
  // opens, logs or otherwise interprets the envelope: it only bounds it.
  inventory(method, auth, body) {
    const now = this.now();
    if (method === 'GET') {
      const device = this.owner(auth);
      this.run('DELETE FROM inventories WHERE device=? AND received<=?', device.id, now - 86400000);
      return this.db.prepare(`SELECT host_ref, received, envelope FROM inventories
        WHERE device=? AND received>? ORDER BY received DESC LIMIT 32`).all(device.id, now - 86400000)
        .map(row => ({ hostRef: row.host_ref, receivedAt: row.received, envelope: JSON.parse(row.envelope) }));
    }
    if (method !== 'PUT') fail(404, 'not_found');
    fields(body, ['hostRef', 'device', 'envelope']);
    // Same host credential as /v1/events; the pairing, not the body, names the
    // device, so a host can only ever write its own device's row.
    if (typeof auth !== 'string' || auth.length !== 43) fail(401, 'unauthorized');
    const hostKey = hash(auth);
    const host = this.get('SELECT h.* FROM hosts h JOIN devices d ON d.id=h.device WHERE h.key=? AND h.active=1 AND d.active=1', hostKey);
    if (!host) fail(401, 'unauthorized');
    if (!validHostRef(body.hostRef)) fail(400, 'invalid_host_ref');
    // Older clients may echo the device they were paired with; it must be this
    // host's device, never another one's.
    if (body.device !== undefined && body.device !== host.device) fail(400, 'invalid_device');
    if (!validEnvelope(body.envelope)) fail(400, 'invalid_inventory');
    const envelope = JSON.stringify(body.envelope);
    if (envelope.length > inventoryBlobLimit) fail(400, 'inventory_too_large');
    // The floor uses the accepted receipt and the host's current tier.
    const interval = this.inventoryInterval(host);
    const previous = this.get('SELECT received FROM inventories WHERE host_key=?', hostKey);
    if (previous && now - previous.received < interval) {
      throw rateLimitError('rate_limit', { now, resetsAt: previous.received + interval });
    }
    this.run(`INSERT INTO inventories (host_key, device, host, host_ref, received, envelope)
      VALUES (?, ?, ?, ?, ?, ?)
      ON CONFLICT(host_key) DO UPDATE SET device=excluded.device, host=excluded.host,
        host_ref=excluded.host_ref, received=excluded.received, envelope=excluded.envelope`,
    hostKey, host.device, host.host, body.hostRef, now, envelope);
    return { accepted: true };
  }
  inventoryInterval(_host) { return 10_000; }
  freeEvent(_host) { return false; }
  validEventAuth(auth) { return typeof auth === 'string' && auth.length === 43; }

  // The time indexes supply the Lth newest event directly, even when a tier
  // change makes the population larger than the new limit. A delayed activity
  // copy belongs to an already admitted event.
  rollingReset(column, key, now, windowMs, limit) {
    const row = this.get(`SELECT created FROM events WHERE ${column}=? AND created>? AND live_only IS NOT 3
      ORDER BY created DESC LIMIT 1 OFFSET ?`, key, now - windowMs, limit - 1);
    return row ? row.created + windowMs : 0;
  }

  checkEventQuota(host, hostKey, now, free) {
    if (free) {
      const day = Math.floor(now / dayMs);
      const usage = this.get('SELECT count FROM free_usage WHERE device=? AND day=?', host.device, day);
      if (usage?.count >= this.freeDailyLimit) {
        throw rateLimitError('free_daily_limit', { now, resetsAt: (day + 1) * dayMs });
      }
    }
    const resetsAt = free ? Math.max(
      this.rollingReset('device', host.device, now, 60_000, this.freeMinuteLimit),
      this.rollingReset('device', host.device, now, 3_600_000, this.freeHourlyLimit),
    ) : Math.max(
      this.rollingReset('device', host.device, now, 60_000, 60),
      this.rollingReset('host_key', hostKey, now, 3_600_000, 600),
      this.rollingReset('device', host.device, now, 3_600_000, 1200),
    );
    if (resetsAt > now) throw rateLimitError('rate_limit', { now, resetsAt });
  }

  owner(auth) {
    if (typeof auth !== 'string' || auth.length !== 43) fail(401, 'unauthorized');
    const device = this.get('SELECT * FROM devices WHERE owner = ?', hash(auth));
    if (!device) fail(401, 'unauthorized');
    return device;
  }
  handle(method, path, auth, body = {}) {
    const now = this.now();
    if (method === 'GET' && path === '/health') return { ok: true };
    // Event refusals and duplicates are read-only. Accepted events wake tick(),
    // which runs the regular maintenance independently of admission.
    if (method !== 'POST' || path !== '/v1/events') this.clean();
    const sshPairing = handleSshPairing(this, method, path, auth, body);
    if (sshPairing !== undefined) return sshPairing;
    if (path === '/v1/live-activity' || path === '/v1/live-activity/token' || path === '/v1/live-activity/auto') {
      return handleActivity(this, method, path, auth, body);
    }
    if (path === '/v1/inventory') return this.inventory(method, auth, body);
    if (method === 'POST' && path === '/v1/register') {
      fields(body, ['invite', 'deviceToken', 'ownerToken', 'bundle', 'transport']);
      const transport = this.transport(body.transport);
      if (transport === 'fcm') {
        if (!validFcmToken(body.deviceToken)) fail(400, 'invalid_token', 'fields.deviceToken');
        if (typeof body.invite !== 'string' || body.invite.length !== 43) fail(400, 'invalid_registration');
      } else {
        if (!validToken(body.deviceToken) || typeof body.invite !== 'string' || body.invite.length !== 43) fail(400, 'invalid_registration');
      }
      if (body.ownerToken !== undefined && (typeof body.ownerToken !== 'string' || !/^[A-Za-z0-9_-]{43}$/.test(body.ownerToken))) fail(400, 'invalid_registration');
      const bundle = this.bundle(body.bundle);
      // New clients persist a CSPRNG owner credential before the first request.
      // Retry can recover a committed registration without consuming another invite.
      if (body.ownerToken) {
        const existing = this.get('SELECT token, bundle, transport FROM devices WHERE owner=?', hash(body.ownerToken));
        if (existing) {
          if (existing.token !== body.deviceToken || existing.bundle !== bundle || (existing.transport || DEFAULT_TRANSPORT) !== transport) {
            fail(409, 'registration_conflict');
          }
          return { ownerToken: body.ownerToken, environment: this.environment };
        }
      }
      if (this.get('SELECT count(*) n FROM devices WHERE active=1').n >= 50000) fail(503, 'capacity');
      if (!this.get('SELECT key FROM invites WHERE key=? AND expires>?', hash(body.invite), now)) fail(401, 'invalid_invite');
      const ownerToken = body.ownerToken ?? secret(), id = secret();
      this.db.transaction(() => {
        if (!this.run('DELETE FROM invites WHERE key=?', hash(body.invite)).changes) fail(401, 'invalid_invite');
        this.run('INSERT INTO devices (id, owner, token, active, environment, bundle, transport) VALUES (?, ?, ?, 1, ?, ?, ?)', id, hash(ownerToken), body.deviceToken, this.environment, bundle, transport);
      });
      return { ownerToken, environment: this.environment };
    }
    if (path === '/v1/device' && method === 'PUT') {
      const device = this.owner(auth);
      fields(body, ['deviceToken', 'bundle', 'transport']);
      const storedTransport = device.transport || DEFAULT_TRANSPORT;
      if (body.transport !== undefined && this.transport(body.transport) !== storedTransport) fail(409, 'registration_conflict');
      if (storedTransport === 'fcm') {
        if (!validFcmToken(body.deviceToken)) fail(400, 'invalid_token', 'fields.deviceToken');
      } else if (!validToken(body.deviceToken)) {
        fail(400, 'invalid_device_token');
      }
      // A refresh keeps the stored bundle; naming another one is a conflict.
      if (body.bundle !== undefined && this.bundle(body.bundle) !== device.bundle) fail(409, 'registration_conflict');
      this.run('UPDATE devices SET token=?, active=1 WHERE id=?', body.deviceToken, device.id);
      return { ok: true };
    }
    if (path === '/v1/device' && method === 'DELETE') {
      const device = this.owner(auth);
      this.db.transaction(() => {
        for (const table of ['events', 'hosts', 'pairs', 'live_activities', 'session_states', 'inventories', 'free_usage']) this.run(`DELETE FROM ${table} WHERE device=?`, device.id);
        this.run('DELETE FROM devices WHERE id=?', device.id);
      });
      return { ok: true };
    }
    if (path === '/v1/pair' && method === 'POST') {
      const device = this.owner(auth);
      fields(body, ['hostId']);
      if (!validId(body.hostId)) fail(400, 'invalid_host_id');
      if (!device.active) fail(409, 'device_inactive');
      if (this.get('SELECT count(*) n FROM hosts WHERE device=?', device.id).n >= 20 &&
          !this.get('SELECT key FROM hosts WHERE device=? AND host=?', device.id, body.hostId)) fail(429, 'host_limit');
      if (this.get('SELECT count(*) n FROM pairs WHERE device=?', device.id).n >= 20) fail(429, 'pair_limit');
      const pairingCode = secret();
      this.run('INSERT INTO pairs VALUES (?, ?, ?, ?)', hash(pairingCode), device.id, body.hostId, now + 300000);
      return { pairingCode, expiresIn: 300 };
    }
    if (path === '/v1/pair/exchange' && method === 'POST') {
      fields(body, ['pairingCode']);
      if (typeof body.pairingCode !== 'string' || body.pairingCode.length !== 43) fail(400, 'invalid_pair');
      const key = hash(body.pairingCode);
      const pair = this.get('SELECT * FROM pairs WHERE code=? AND expires>?', key, now);
      if (!pair || !this.get('SELECT id FROM devices WHERE id=? AND active=1', pair.device)) fail(401, 'invalid_pair');
      // Recheck at exchange, not just code creation: several pending codes can race.
      if (this.get('SELECT count(*) n FROM hosts WHERE device=?', pair.device).n >= 20 &&
          !this.get('SELECT key FROM hosts WHERE device=? AND host=?', pair.device, pair.host)) fail(429, 'host_limit');
      const hostToken = secret();
      this.db.transaction(() => {
        if (!this.run('DELETE FROM pairs WHERE code=?', key).changes) fail(401, 'invalid_pair');
        // Re-pairing rotates the credential and cancels the old host's pending events.
        this.run("UPDATE events SET state='revoked', context_json=NULL, details_json=NULL, start_json=NULL, e2e_json=NULL, route_json=NULL WHERE device=? AND host=? AND state='queued'", pair.device, pair.host);
        this.run('DELETE FROM live_activities WHERE device=? AND host=?', pair.device, pair.host);
        // The blob belongs to the credential being replaced: never serve it to
        // the phone under the new one (the Hook republishes at once).
        this.run('DELETE FROM inventories WHERE device=? AND host=?', pair.device, pair.host);
        this.run('INSERT INTO hosts (key, device, host, active) VALUES (?, ?, ?, 1) ON CONFLICT(device,host) DO UPDATE SET key=excluded.key, active=1', hash(hostToken), pair.device, pair.host);
      });
      return { hostToken, hostId: pair.host };
    }
    if (path === '/v1/hosts/revoke' && method === 'POST') {
      const device = this.owner(auth);
      fields(body, ['hostId']);
      if (!validId(body.hostId)) fail(400, 'invalid_host_id');
      this.run('UPDATE hosts SET active=0 WHERE device=? AND host=?', device.id, body.hostId);
      this.run('DELETE FROM live_activities WHERE device=? AND host=?', device.id, body.hostId);
      this.run('DELETE FROM pairs WHERE device=? AND host=?', device.id, body.hostId);
      this.run('DELETE FROM session_states WHERE device=? AND host=?', device.id, body.hostId);
      this.run('DELETE FROM inventories WHERE device=? AND host=?', device.id, body.hostId);
      this.run("UPDATE events SET state='revoked', context_json=NULL, details_json=NULL, start_json=NULL, e2e_json=NULL, route_json=NULL WHERE device=? AND host=? AND state='queued'", device.id, body.hostId);
      return { ok: true };
    }
    if (path === '/v1/events' && method === 'POST') {
      return this.db.transaction(() => {
        fields(body, ['eventId', 'status', 'context', 'e2e', 'routeE2E', 'hostRef', 'silent', 'liveLines', 'at', 'counts', 'totalCount', ...detailFields]);
        // `at`: the event's own time (ms), optional (old Hooks send none). A time
        // ahead of the relay's clock counts as now + AT_SKEW_MS.
        if (body.at !== undefined && (!Number.isSafeInteger(body.at) || body.at <= 0)) fail(400, 'invalid_fields', 'fields.at');
        let context, details, sealed, numeric;
        try { numeric = activityCounts(body); } catch (error) { fail(400, error.message, error.field); }
        try { context = taskContext(body.context); } catch (error) { fail(400, 'invalid_context', error.field); }
        try { details = agentDetails(body); } catch (error) { fail(400, 'invalid_details', error.field); }
        try { sealed = e2ePayload(body); } catch (error) { fail(400, error.message ?? 'invalid_e2e', error.field); }
        if (context && context.route !== body.eventId) fail(400, 'invalid_context', 'context.route');
        if (!validId(body.eventId) || !['completed', 'failed', 'attention'].includes(body.status)) fail(400, 'invalid_event');
        if (sealed) {
          // A private event: the category and the routing bit are all the relay
          // keeps readable. Plaintext details exist only when the pairing opted in
          // to Live Activity lines, and are used for that activity alone.
          if (sealed.liveLines && !details) fail(400, 'invalid_details', 'details.category');
          details = { ...(details ?? {}), visibility: sealed.silent ? 'silent' : 'banner' };
          if (!sealed.liveLines) {
            details = { category: details.category, visibility: details.visibility };
            context = undefined;
          }
        }
        if (!this.validEventAuth(auth)) fail(401, 'unauthorized');
        const hostKey = hash(auth);
        const host = this.get('SELECT h.*, d.transport AS device_transport FROM hosts h JOIN devices d ON d.id=h.device WHERE h.key=? AND h.active=1 AND d.active=1', hostKey);
        if (!host) fail(401, 'unauthorized');
        const isFcm = (host.device_transport || DEFAULT_TRANSPORT) === 'fcm';
        // FCM devices do not use APNs Live Activity: never persist plaintext
        // liveLines details or routing context for sealed FCM events.
        if (sealed && isFcm) {
          details = { category: details.category, visibility: details.visibility };
          context = undefined;
        }
        const liveLinesFlag = sealed?.liveLines && !isFcm ? 1 : 0;
        const free = this.freeEvent(host);
        const previous = this.get('SELECT status FROM events WHERE host_key=? AND event_id=?', hostKey, body.eventId);
        if (previous) {
          if (previous.status !== body.status) fail(409, 'event_conflict');
          return { accepted: true, duplicate: true };
        }
        this.checkEventQuota(host, hostKey, now, free);
        if (this.get("SELECT count(*) n FROM events WHERE state='queued'").n >= 10000) fail(503, 'capacity');
        if (free) {
          this.run(`INSERT INTO free_usage (device, day, count) VALUES (?, ?, 1)
            ON CONFLICT(device) DO UPDATE SET
            count=CASE WHEN free_usage.day=excluded.day THEN free_usage.count+1 ELSE 1 END,
            day=excluded.day`, host.device, Math.floor(now / dayMs));
        }
        this.run("INSERT INTO events (host_key,event_id,device,host,status,created,expires,due,attempts,state,context_json,details_json,e2e_json,route_json,host_ref,live_lines,counts_json) VALUES (?, ?, ?, ?, ?, ?, ?, ?, 0, 'queued', ?, ?, ?, ?, ?, ?, ?)", hostKey, body.eventId, host.device, host.host, body.status, now, now + 300000, now, context ? JSON.stringify(context) : null, details ? JSON.stringify(details) : null, sealed ? JSON.stringify(sealed.e2e) : null, sealed?.route && !isFcm ? JSON.stringify(sealed.route) : null, sealed ? sealed.hostRef : null, liveLinesFlag, numeric ? JSON.stringify(numeric) : null);
        if (sealed && (host.host_ref !== sealed.hostRef || host.live_lines !== liveLinesFlag)) {
          // One hostRef per pairing, learnt from the events it seals.
          this.run('UPDATE hosts SET host_ref=?, live_lines=? WHERE device=? AND host=?', sealed.hostRef, liveLinesFlag, host.device, host.host);
          if (!liveLinesFlag) {
            this.run('DELETE FROM session_states WHERE device=? AND host=?', host.device, host.host);
            this.run('UPDATE live_activities SET last_content=NULL,last_push_at=NULL WHERE device=? AND host=?', host.device, host.host);
          }
        }
        const at = body.at === undefined ? undefined : Math.min(body.at, now + AT_SKEW_MS);
        const freshCounts = host.counts_at == null || (at ?? now) >= host.counts_at;
        const countsJSON = numeric ? JSON.stringify(numeric) : null;
        if ((numeric || host.counts_json) && freshCounts) {
          this.run('UPDATE hosts SET counts_json=?, counts_at=? WHERE device=? AND host=?',
            countsJSON, at ?? now, host.device, host.host);
        }
        let live;
        if (!isFcm) {
          live = showOnActivity(this, host.device, host.host, body.eventId, details, at);
          recordSession(this, host.device, host.host, details, body.status, now, at);
          if (numeric && freshCounts && (live === 'took' || (live === 'kept' && countsJSON !== host.counts_json))) {
            const event = this.get('SELECT * FROM events WHERE host_key=? AND event_id=?', hostKey, body.eventId);
            scheduleActivityUpdate(this, event, now, live);
          }
          maybeAutoStart(this, host.device, host.host, now, { category: details?.category, status: body.status });
        }
        return { accepted: true, duplicate: false, ...(live ? { live } : {}) };
      });
    }
    fail(404, 'not_found');
  }
  async tick() {
    if (this.busy) return false;
    this.busy = true;
    try {
      this.clean();
      let event, device;
      const now = this.now();
      // Skip a bounded batch of dead due rows before doing any network work.
      for (let skipped = 0; skipped < 10; skipped++) {
        event = this.get("SELECT * FROM events WHERE state='queued' AND due<=? ORDER BY due LIMIT 1", now);
        if (!event) return skipped > 0;
        let state, reason;
        if (event.expires <= now) state = 'expired';
        else if (event.attempts >= 3) state = 'failed';
        else {
          device = this.get('SELECT d.* FROM devices d JOIN hosts h ON d.id=h.device WHERE h.key=? AND h.active=1 AND d.active=1', event.host_key);
          if (!device) state = 'revoked';
          else if ((device.transport || DEFAULT_TRANSPORT) === 'apns' && !this.bundleEnabled(device.bundle)) {
            state = 'failed';
            reason = 'TopicDisabled';
          }
        }
        if (!state) break;
        this.run(`UPDATE events SET state=?, apns_reason=?, context_json=NULL, details_json=NULL,
          start_json=NULL, e2e_json=NULL, route_json=NULL WHERE host_key=? AND event_id=? AND state='queued'`,
        state, reason ?? event.apns_reason, event.host_key, event.event_id);
        event = null;
      }
      if (!event) return true;
      const deviceTransport = device.transport || DEFAULT_TRANSPORT;
      // ActivityKit timestamps have second precision. Keep successive updates
      // ordered without inventing future timestamps or running an idle poll.
      if (deviceTransport === 'apns') {
        const previousActivity = this.get(`SELECT last_timestamp FROM live_activities
          WHERE device=? AND host=? AND COALESCE(push_event_id,latest_event_id)=? AND expires>? AND token IS NOT NULL`,
        device.id, event.host, event.event_id, this.now());
        if (previousActivity?.last_timestamp >= Math.floor(this.now() / 1000)) {
          this.run('UPDATE events SET due=? WHERE host_key=? AND event_id=?',
            (previousActivity.last_timestamp + 1) * 1000, event.host_key, event.event_id);
          return true;
        }
      }
      // Persist before network; process restart waits instead of immediately flooding APNs/FCM.
      const attempts = event.attempts + 1;
      this.run('UPDATE events SET attempts=?, due=? WHERE host_key=? AND event_id=?', attempts, this.now() + 30000, event.host_key, event.event_id);
      let result;
      if (deviceTransport === 'fcm') {
        if (event.live_only) {
          // Skip iOS-only APNs Live Activity events cleanly for FCM devices.
          result = { ok: true, accepted: true, status: 200, permanent: false, retryable: false };
        } else if (!this.deliverFcm) {
          result = { ok: false, accepted: false, retryable: true, permanent: false, reason: 'fcm_not_configured' };
        } else {
          const counts = event.counts_json ? JSON.parse(event.counts_json) : undefined;
          try { result = await this.deliverFcm({ device, event, counts }); }
          catch { result = { retryable: true }; }
        }
      } else {
        const activity = () => {
          const row = this.get(`SELECT * FROM live_activities
            WHERE device=? AND host=? AND COALESCE(push_event_id,latest_event_id)=? AND expires>? AND token IS NOT NULL`,
          device.id, event.host, event.event_id, this.now());
          if (row) {
            event.previousItems = lastActivityContent(row)?.items ?? [];
            this.run('UPDATE live_activities SET last_timestamp=? WHERE device=? AND activity_id=?',
              Math.floor(this.now() / 1000), device.id, row.activity_id);
          }
          return row;
        };
        const invalidateActivity = row => this.run('UPDATE live_activities SET token=NULL WHERE device=? AND activity_id=? AND token=?', device.id, row.activity_id, row.token);
        event.aggregate = event.host_ref && event.live_lines !== 1 && event.counts_json ? undefined : aggregate(this, device.id, event.host, this.now());
        const startTokenRejected = row => this.run('UPDATE devices SET start_token=NULL WHERE id=? AND start_token=?', row.id, row.start_token);
        const activityPushed = (row, request) => rememberActivityPush(this, row, request);
        try { result = await this.deliver({ device, event, activity, invalidateActivity, startTokenRejected, activityPushed }); }
        catch { result = { retryable: true }; } // Timeout is ambiguous; delivery is not exactly-once.
      }
      if (result.invalidateDevice || result.reason === 'BadDeviceToken' || result.reason === 'DeviceTokenNotForTopic') {
        // A token refresh while the push request was in flight must remain active.
        this.run('UPDATE devices SET active=0 WHERE id=? AND token=?', device.id, device.token);
      }
      const accepted = Boolean(result.accepted ?? result.ok);
      const state = accepted ? 'accepted' : result.retryable && attempts < 3 && this.now() < event.expires ? 'queued' : 'failed';
      if (event.live_only === 3 && state !== 'queued') {
        this.run('DELETE FROM events WHERE host_key=? AND event_id=? AND live_only=3', event.host_key, event.event_id);
        return true;
      }
      const erase = state === 'queued' ? '' :
        ', context_json=NULL, details_json=NULL, start_json=NULL, e2e_json=NULL, route_json=NULL';
      this.run(`UPDATE events SET state=?, due=?, apns_status=?, apns_reason=?${erase}
        WHERE host_key=? AND event_id=? AND state='queued'`, state,
        this.now() + 15000 * 2 ** attempts, Number.isInteger(result.status) ? result.status : null,
        /^[A-Za-z0-9_]{1,80}$/.test(result.reason ?? '') ? result.reason : null, event.host_key, event.event_id);
      return true;
    } finally { this.busy = false; }
  }
}

// `token(config)` signs the APNs provider JWT (node:crypto or WebCrypto);
// `send(request)` performs the HTTP/2 POST (node:http2 or Worker fetch).
// A sealed event carries the envelope, its hostRef and the two routing bits the
// relay needs: silent, and whether the Live Activity may use plaintext lines.
const sealedFields = (event, silent) => event.e2e_json ? {
  e2e: JSON.parse(event.e2e_json), hostRef: event.host_ref,
  // `silent` overrides when the activity already alerted (then this push is the
  // inbox-only copy); otherwise the Hook's routing bit decides.
  silent: silent ?? JSON.parse(event.details_json ?? '{}').visibility === 'silent',
  liveLines: event.live_lines === 1,
} : {};

export function apnsDelivery(config, send, now = Date.now, token = providerToken) {
  let jwt, issued = 0;
  return async ({ device, event, activity, invalidateActivity, startTokenRejected, activityPushed }) => {
    if (!jwt || now() - issued >= 3000000) {
      jwt = await token({ ...config, now: now() }); issued = now();
    }
    let request = notificationRequest({ jwt, deviceToken: device.token, environment: device.environment,
      topic: device.bundle, now: now(), event: { status: event.status, eventId: event.event_id, hostId: event.host,
        context: event.context_json ? JSON.parse(event.context_json) : undefined,
        details: event.details_json ? JSON.parse(event.details_json) : undefined,
        ...sealedFields(event) } });
    // Preserve original event deadline across retries. A session's turn results
    // replace each other (Moshi keeps one row per session); others collapse
    // only pending duplicates.
    const details = event.details_json ? JSON.parse(event.details_json) : undefined;
    // Resolve AFTER any Pro verification await. Old retries cannot replace the
    // newest task, and a revoked/rotated activity cannot borrow a device token.
    const live = activity?.();
    if (event.live_only === 2) {
      // Push-to-start (iOS 17.2+): the system creates the activity; the app then
      // registers its update token with the one-time ticket in the attributes.
      if (!device.start_token || !event.start_json) return { accepted: true, status: 200 };
      const result = await send(startActivityRequest({ device, event, jwt, now: now() }));
      if (result.invalidateDevice || ['BadDeviceToken', 'DeviceTokenNotForTopic'].includes(result.reason)) {
        startTokenRejected?.(device);
      }
      // Never let the start token's verdict reach the ordinary device token.
      return { status: result.status, accepted: true };
    }
    if (event.live_only) {
      // Follow-time sync: Live Activity only, never an ordinary notification.
      if (!live) return { accepted: true, status: 200 };
      const request = liveActivityRequest({ device, activity: live, event, jwt, now: now() });
      const result = await send(request);
      if (result.accepted) activityPushed?.(live, request);
      if (result.invalidateDevice || ['BadDeviceToken', 'DeviceTokenNotForTopic'].includes(result.reason)) invalidateActivity?.(live);
      // The activity token's verdict (reason included) must not disable the device.
      return { status: result.status, accepted: true };
    }
    // A banner event on a host the phone already follows: the Live Activity
    // alerts (screen on, sound, island expands) and the ordinary push goes out
    // silent, for the inbox only. Two cards for one question was the bug.
    const banner = details ? details.visibility !== 'silent' : true;
    let alerted = false;
    if (live) {
      try {
        const liveRequest = liveActivityRequest({ device, activity: live, event, jwt, now: now(), alert: banner });
        const result = await send(liveRequest);
        if (result.accepted) activityPushed?.(live, liveRequest);
        if (result.invalidateDevice || ['BadDeviceToken', 'DeviceTokenNotForTopic'].includes(result.reason)) invalidateActivity?.(live);
        alerted = banner && result.accepted;
      } catch { /* Ordinary notification remains independent and available. */ }
    }
    if (alerted) {
      request = notificationRequest({ jwt, deviceToken: device.token, environment: device.environment,
        topic: device.bundle, now: now(), event: { status: event.status, eventId: event.event_id, hostId: event.host,
          context: event.context_json ? JSON.parse(event.context_json) : undefined,
          details: { ...details, visibility: 'silent' }, ...sealedFields(event, true) } });
    }
    request.headers['apns-expiration'] = String(Math.floor(event.expires / 1000));
    request.headers['apns-collapse-id'] = details?.session && details.category === 'task_complete'
      ? hash(`${event.host_key}:${details.session}:turn`) : hash(`${event.host_key}:${event.event_id}`);
    return send(request);
  };
}

export function fcmDelivery(serviceAccountOrClient, {
  fetchFn = fetch,
  now = Date.now,
  signAssertion = fcmAssertionJwt,
  refreshBufferMs = 300_000,
  timeoutMs = 10_000,
} = {}) {
  const client = typeof serviceAccountOrClient?.deliver === 'function'
    ? serviceAccountOrClient
    : createFcmClient({ serviceAccount: serviceAccountOrClient, signAssertion, fetchFn, now, refreshBufferMs, timeoutMs });
  return async ({ device, event, counts }) => {
    if (event.live_only) return { ok: true, accepted: true, status: 200, permanent: false, retryable: false };
    const resolvedCounts = counts ?? (event.counts_json ? JSON.parse(event.counts_json) : undefined);
    return client.deliver({
      deviceToken: device.token,
      counts: resolvedCounts,
      event: {
        status: event.status,
        eventId: event.event_id,
        hostId: event.host,
        expires: event.expires,
        context: event.context_json ? JSON.parse(event.context_json) : undefined,
        details: event.details_json ? JSON.parse(event.details_json) : undefined,
        ...sealedFields(event),
      },
    });
  };
}

