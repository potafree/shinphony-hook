import test from 'node:test';
import assert from 'node:assert/strict';
import { generateKeyPairSync, verify } from 'node:crypto';
import { DatabaseSync } from 'node:sqlite';
import { Relay, nodeDatabase } from './relay.mjs';
import { apnsDelivery, fcmDelivery } from './relay-core.mjs';
import { withPro } from './pro-relay-core.mjs';
import {
  TRANSPORTS,
  DEFAULT_TRANSPORT,
  validFcmToken,
  parseServiceAccount,
  fcmAssertionJwt,
  fcmNotificationRequest,
  classifyFcmError,
} from './fcm-core.mjs';
import { createFcmTransport, deliverFcm } from './fcm.mjs';
import { webFcmAssertionJwt, createWebFcmTransport } from '../worker/src/fcm-web.mjs';

const clock = 1_800_000_000_000;
const { privateKey: rsaPrivateKey, publicKey: rsaPublicKey } = generateKeyPairSync('rsa', {
  modulusLength: 2048,
  privateKeyEncoding: { type: 'pkcs8', format: 'pem' },
  publicKeyEncoding: { type: 'spki', format: 'pem' },
});
const { privateKey: ecPrivateKey } = generateKeyPairSync('ec', {
  namedCurve: 'prime256v1',
  privateKeyEncoding: { type: 'pkcs8', format: 'pem' },
  publicKeyEncoding: { type: 'spki', format: 'pem' },
});

const testServiceAccount = {
  project_id: 'example-proj-1234',
  client_email: 'fcm-relay@example-proj-1234.iam.example.invalid',
  private_key: rsaPrivateKey,
  token_uri: 'https://oauth2.example.invalid/token',
};

const sampleFcmToken = `d0123456789:APA91b${'A'.repeat(120)}_end-0`;
const sampleFcmToken2 = `d9876543210:APA91b${'B'.repeat(120)}_end-1`;
const sampleApnsToken = 'a'.repeat(64);
const sampleEnvelope = {
  v: 1,
  epk: Buffer.alloc(32, 1).toString('base64url'),
  n: Buffer.alloc(12, 2).toString('base64url'),
  ct: Buffer.alloc(48, 3).toString('base64url'),
};
const sampleHostRef = Buffer.alloc(16, 4).toString('base64url');
const sampleCounts = { counts: { working: 2, attention: 1, failed: 0, completed: 1 }, totalCount: 4 };

function decodeJwtParts(jwt) {
  const parts = jwt.split('.');
  assert.equal(parts.length, 3);
  return {
    header: JSON.parse(Buffer.from(parts[0], 'base64url').toString('utf8')),
    payload: JSON.parse(Buffer.from(parts[1], 'base64url').toString('utf8')),
    signingInput: `${parts[0]}.${parts[1]}`,
    signature: Buffer.from(parts[2], 'base64url'),
  };
}

function jsonResponse(status, body) {
  return new Response(typeof body === 'string' ? body : JSON.stringify(body), {
    status,
    headers: { 'content-type': 'application/json' },
  });
}

test('transport constants and validFcmToken enforce strict ASCII token rules', () => {
  assert.deepEqual(TRANSPORTS, ['apns', 'fcm']);
  assert.equal(DEFAULT_TRANSPORT, 'apns');
  assert.equal(validFcmToken(sampleFcmToken), true);
  assert.equal(validFcmToken('a'.repeat(32)), true);
  assert.equal(validFcmToken('a'.repeat(4096)), true);

  for (const bad of [
    '',
    null,
    undefined,
    12345,
    'a'.repeat(31),
    'a'.repeat(4097),
    `${'a'.repeat(32)} space`,
    `${'a'.repeat(32)}\nnewline`,
    `${'a'.repeat(32)}\x00null`,
    `${'a'.repeat(32)}/slash`,
    `${'a'.repeat(32)}界`,
  ]) {
    assert.equal(validFcmToken(bad), false, `expected invalid token: ${String(bad)}`);
  }
});

test('parseServiceAccount validates required fields and enforces HTTPS token_uri', () => {
  const parsed = parseServiceAccount(JSON.stringify({
    project_id: 'example-proj-1234',
    client_email: 'relay@example-proj.test',
    private_key: rsaPrivateKey,
  }));
  assert.equal(parsed.projectId, 'example-proj-1234');
  assert.equal(parsed.clientEmail, 'relay@example-proj.test');
  assert.equal(parsed.privateKey, rsaPrivateKey);
  assert.equal(parsed.tokenUri, 'https://oauth2.googleapis.com/token');

  const custom = parseServiceAccount(testServiceAccount);
  assert.equal(custom.tokenUri, 'https://oauth2.example.invalid/token');

  assert.throws(() => parseServiceAccount('not-json'));
  assert.throws(() => parseServiceAccount({ ...testServiceAccount, project_id: 'BAD_UPPER' }));
  assert.throws(() => parseServiceAccount({ ...testServiceAccount, project_id: 'abc' }));
  assert.throws(() => parseServiceAccount({ ...testServiceAccount, client_email: 'not-an-email' }));
  assert.throws(() => parseServiceAccount({ ...testServiceAccount, private_key: 'not-a-pem' }));
  assert.throws(() => parseServiceAccount({ ...testServiceAccount, token_uri: 'http://oauth2.example.invalid/token' }));
});

test('fcmAssertionJwt builds and signs a valid RS256 OAuth2 assertion verifiable by RSA public key', () => {
  const sa = parseServiceAccount(testServiceAccount);
  const jwt = fcmAssertionJwt({ ...sa, now: clock });
  const { header, payload, signingInput, signature } = decodeJwtParts(jwt);

  assert.deepEqual(header, { alg: 'RS256', typ: 'JWT' });
  assert.equal(payload.iss, sa.clientEmail);
  assert.equal(payload.scope, 'https://www.googleapis.com/auth/firebase.messaging');
  assert.equal(payload.aud, sa.tokenUri);
  assert.equal(payload.iat, Math.floor(clock / 1000));
  assert.equal(payload.exp, Math.floor(clock / 1000) + 3600);
  assert.equal(verify('RSA-SHA256', Buffer.from(signingInput), rsaPublicKey, signature), true);

  assert.throws(() => fcmAssertionJwt({ ...sa, privateKey: ecPrivateKey, now: clock }));
});

test('worker/src/fcm-web.mjs webFcmAssertionJwt produces a valid RS256 signature via WebCrypto', async () => {
  const sa = parseServiceAccount(testServiceAccount);
  const jwt = await webFcmAssertionJwt({ ...sa, now: clock });
  const { header, payload, signingInput, signature } = decodeJwtParts(jwt);

  assert.deepEqual(header, { alg: 'RS256', typ: 'JWT' });
  assert.equal(payload.iss, sa.clientEmail);
  assert.equal(payload.scope, 'https://www.googleapis.com/auth/firebase.messaging');
  assert.equal(payload.aud, sa.tokenUri);
  assert.equal(payload.iat, Math.floor(clock / 1000));
  assert.equal(payload.exp, Math.floor(clock / 1000) + 3600);
  assert.equal(verify('RSA-SHA256', Buffer.from(signingInput), rsaPublicKey, signature), true);
});

test('fcmNotificationRequest builds data-only high-priority sealed E2E message with zero plaintext', () => {
  const req = fcmNotificationRequest({
    deviceToken: sampleFcmToken,
    projectId: 'example-proj-1234',
    accessToken: 'ya29.test-access-token',
    now: clock,
    counts: sampleCounts,
    event: {
      eventId: 'evt-sealed-1',
      hostId: 'host-1',
      status: 'attention',
      e2e: sampleEnvelope,
      hostRef: sampleHostRef,
      silent: false,
      details: {
        category: 'question',
        title: 'TOP_SECRET_TITLE',
        body: 'TOP_SECRET_BODY',
        project: 'TOP_SECRET_PROJECT',
      },
    },
  });

  assert.equal(req.url, 'https://fcm.googleapis.com/v1/projects/example-proj-1234/messages:send');
  assert.equal(req.headers.authorization, 'Bearer ya29.test-access-token');
  assert.equal(req.headers['content-type'], 'application/json');

  const parsed = JSON.parse(req.body);
  assert.equal(parsed.message.token, sampleFcmToken);
  assert.equal('notification' in parsed.message, false);
  assert.equal('notification' in parsed.message.android, false);
  assert.equal(parsed.message.android.priority, 'high');
  assert.equal(parsed.message.android.ttl, '300s');

  const { data } = parsed.message;
  for (const [k, v] of Object.entries(data)) {
    assert.equal(typeof v, 'string', `data.${k} must be a string`);
  }
  assert.equal(data.v, '1');
  assert.equal(data.event_id, 'evt-sealed-1');
  assert.equal(data.host_id, 'host-1');
  assert.equal(data.server_id, 'host-1');
  assert.equal(data.status, 'attention');
  assert.deepEqual(JSON.parse(data.e2e), sampleEnvelope);
  assert.equal(data.host_ref, sampleHostRef);
  assert.equal(data.silent, '0');
  assert.equal(data.category, 'question');
  assert.deepEqual(JSON.parse(data.counts_json), sampleCounts);

  assert.equal(req.body.includes('TOP_SECRET_TITLE'), false);
  assert.equal(req.body.includes('TOP_SECRET_BODY'), false);
  assert.equal(req.body.includes('TOP_SECRET_PROJECT'), false);
  assert.equal('title' in data, false);
  assert.equal('body' in data, false);
});

test('fcmNotificationRequest handles unsealed legacy events, rejects invalid tokens and >4096-byte payloads', () => {
  const req = fcmNotificationRequest({
    deviceToken: sampleFcmToken,
    projectId: 'example-proj-1234',
    accessToken: 'ya29.test-access-token',
    now: clock,
    event: {
      eventId: 'evt-legacy-1',
      hostId: 'host-1',
      status: 'completed',
      details: {
        category: 'task_complete',
        title: '**Build** finished',
        body: 'All checks passed',
        visibility: 'banner',
      },
    },
  });

  const parsed = JSON.parse(req.body);
  assert.equal('notification' in parsed.message, false);
  assert.equal(parsed.message.android.priority, 'high');
  assert.equal(parsed.message.data.title, 'Build finished');
  assert.equal(parsed.message.data.body, 'All checks passed');
  assert.equal(parsed.message.data.category, 'task_complete');
  assert.equal(parsed.message.data.silent, '0');
  assert.equal(parsed.message.data.server_id, 'host-1');

  assert.throws(() => fcmNotificationRequest({
    deviceToken: 'too-short',
    projectId: 'example-proj-1234',
    accessToken: 'ya29.test',
    event: { eventId: 'e1', hostId: 'h1', status: 'completed' },
  }));

  // Force total JSON payload over 4096 bytes using a large valid FCM token + large valid E2E envelope.
  const largeEnvelope = {
    v: 1,
    epk: Buffer.alloc(32, 1).toString('base64url'),
    n: Buffer.alloc(12, 2).toString('base64url'),
    ct: Buffer.alloc(2000, 3).toString('base64url'),
  };
  assert.throws(() => fcmNotificationRequest({
    deviceToken: 'x'.repeat(2000),
    projectId: 'example-proj-1234',
    accessToken: 'ya29.test',
    event: {
      eventId: 'e1',
      hostId: 'h1',
      status: 'completed',
      e2e: largeEnvelope,
      hostRef: sampleHostRef,
      details: { category: 'task_complete' },
    },
  }), /too large/i);
});

test('classifyFcmError maps UNREGISTERED / INVALID_ARGUMENT to permanent and 429/5xx to retryable', () => {
  const unregistered = classifyFcmError(404, JSON.stringify({
    error: {
      code: 404,
      message: 'Requested entity was not found.',
      status: 'NOT_FOUND',
      details: [{ '@type': 'type.googleapis.com/google.firebase.fcm.v1.FcmError', errorCode: 'UNREGISTERED' }],
    },
  }));
  assert.equal(unregistered.permanent, true);
  assert.equal(unregistered.retryable, false);
  assert.equal(unregistered.reason, 'UNREGISTERED');

  const invalidToken = classifyFcmError(400, JSON.stringify({
    error: {
      code: 400,
      message: 'The registration token is not a valid FCM registration token',
      status: 'INVALID_ARGUMENT',
      details: [{ '@type': 'type.googleapis.com/google.firebase.fcm.v1.FcmError', errorCode: 'INVALID_ARGUMENT' }],
    },
  }));
  assert.equal(invalidToken.permanent, true);
  assert.equal(invalidToken.retryable, false);
  assert.equal(invalidToken.reason, 'INVALID_ARGUMENT');

  const quota = classifyFcmError(429, JSON.stringify({
    error: {
      code: 429,
      status: 'RESOURCE_EXHAUSTED',
      details: [{ errorCode: 'QUOTA_EXCEEDED' }],
    },
  }));
  assert.equal(quota.permanent, false);
  assert.equal(quota.retryable, true);
  assert.equal(quota.reason, 'QUOTA_EXCEEDED');

  const unavailable = classifyFcmError(503, JSON.stringify({
    error: { code: 503, status: 'UNAVAILABLE' },
  }));
  assert.equal(unavailable.permanent, false);
  assert.equal(unavailable.retryable, true);
});

test('FCM transport caches OAuth2 token, deduplicates concurrent fetches, and refreshes early before expiry', async () => {
  let now = clock;
  let oauthCalls = 0;
  let fcmCalls = 0;
  let releaseOAuth;
  const oauthGate = new Promise(resolve => { releaseOAuth = resolve; });

  const fetchFn = async (url, init) => {
    if (url === testServiceAccount.token_uri) {
      const callNum = ++oauthCalls;
      assert.equal(init.method, 'POST');
      const params = new URLSearchParams(init.body);
      assert.equal(params.get('grant_type'), 'urn:ietf:params:oauth:grant-type:jwt-bearer');
      const { signingInput, signature } = decodeJwtParts(params.get('assertion'));
      assert.equal(verify('RSA-SHA256', Buffer.from(signingInput), rsaPublicKey, signature), true);
      if (callNum === 1) await oauthGate;
      return jsonResponse(200, { access_token: `tok-${callNum}`, expires_in: 3600 });
    }
    fcmCalls++;
    assert.equal(url, 'https://fcm.googleapis.com/v1/projects/example-proj-1234/messages:send');
    return jsonResponse(200, { name: `projects/example-proj-1234/messages/${fcmCalls}` });
  };

  const client = createFcmTransport(testServiceAccount, { fetchFn, now: () => now });
  const payload = i => ({
    deviceToken: sampleFcmToken,
    event: { eventId: `evt-${i}`, hostId: 'host-1', status: 'completed' },
  });

  // 4 concurrent deliveries share a single OAuth2 token exchange (single-flight).
  const pending = Promise.all([1, 2, 3, 4].map(i => client.deliver(payload(i))));
  releaseOAuth();
  const results = await pending;
  assert.equal(oauthCalls, 1);
  assert.equal(fcmCalls, 4);
  for (const r of results) {
    assert.equal(r.ok, true);
    assert.equal(r.status, 200);
    assert.equal(r.permanent, false);
  }

  // 50 minutes later (10 min before expiry): still uses cached token.
  now += 50 * 60 * 1000;
  await client.deliver(payload(5));
  assert.equal(oauthCalls, 1);

  // 55 minutes + 1s after issue (within 5 min early-refresh window): refreshes token.
  now = clock + 55 * 60 * 1000 + 1000;
  await client.deliver(payload(6));
  assert.equal(oauthCalls, 2);
});

test('deliverFcm and WebCrypto createWebFcmTransport deliver offline via injected fetch', async () => {
  const seen = [];
  const fetchFn = async (url, init) => {
    seen.push({ url, auth: init.headers?.authorization });
    if (url === testServiceAccount.token_uri) {
      return jsonResponse(200, { access_token: 'web-tok-1', expires_in: 3600 });
    }
    return jsonResponse(200, { name: 'projects/example-proj-1234/messages/1' });
  };

  const nodeRes = await deliverFcm({
    serviceAccount: testServiceAccount,
    deviceToken: sampleFcmToken,
    event: { eventId: 'evt-node', hostId: 'host-1', status: 'completed' },
    fetchFn,
    now: () => clock,
  });
  assert.equal(nodeRes.ok, true);
  assert.equal(nodeRes.status, 200);
  assert.equal(nodeRes.permanent, false);

  const webClient = createWebFcmTransport(testServiceAccount, { fetchFn, now: () => clock });
  const webRes = await webClient.deliver({
    deviceToken: sampleFcmToken,
    event: { eventId: 'evt-web', hostId: 'host-1', status: 'attention', e2e: sampleEnvelope, hostRef: sampleHostRef, details: { category: 'question' } },
  });
  assert.equal(webRes.ok, true);
  assert.equal(webRes.status, 200);
  assert.equal(seen.filter(s => s.url.includes('fcm.googleapis.com')).length, 2);
});

test('Relay migrates legacy devices table without transport column to apns default', () => {
  const raw = new DatabaseSync(':memory:');
  raw.exec(`CREATE TABLE devices (id TEXT PRIMARY KEY, owner TEXT UNIQUE, token TEXT, active INTEGER, environment TEXT);
    INSERT INTO devices VALUES ('legacy-dev', 'owner-hash', '${sampleApnsToken}', 1, 'sandbox');`);
  const adapter = {
    exec: sql => raw.exec(sql),
    prepare: sql => raw.prepare(sql),
    columns: table => raw.prepare(`PRAGMA table_info(${table})`).all().map(c => c.name),
    transaction(fn) { raw.exec('BEGIN IMMEDIATE'); try { const r = fn(); raw.exec('COMMIT'); return r; } catch (e) { raw.exec('ROLLBACK'); throw e; } },
    close: () => raw.close(),
  };
  const relay = new Relay({ db: adapter, now: () => clock });
  try {
    assert.equal(adapter.columns('devices').includes('transport'), true);
    const row = relay.get('SELECT transport, bundle FROM devices WHERE id=?', 'legacy-dev');
    assert.equal(row.transport, 'apns');
  } finally {
    relay.close();
  }
});

test('Relay routes apns and fcm devices independently, skips Live Activity for fcm, and deactivates on UNREGISTERED', async t => {
  let now = clock;
  const apnsPushes = [];
  const fcmRequests = [];
  let nextFcmResponse = () => jsonResponse(200, { name: 'projects/example-proj-1234/messages/ok' });

  const fcmFetch = async (url, init) => {
    if (url === testServiceAccount.token_uri) {
      return jsonResponse(200, { access_token: 'relay-fcm-tok', expires_in: 3600 });
    }
    fcmRequests.push({ url, headers: init.headers, body: JSON.parse(init.body) });
    return nextFcmResponse();
  };

  const relay = new Relay({
    path: ':memory:',
    now: () => now,
    deliver: apnsDelivery({}, async req => { apnsPushes.push(req); return { accepted: true, status: 200 }; }, () => now, async () => 'apns-jwt'),
    deliverFcm: fcmDelivery(testServiceAccount, { fetchFn: fcmFetch, now: () => now }),
  });
  t.after(() => relay.close());

  // 1. Reject invalid transport and invalid FCM token with 400.
  assert.throws(() => relay.handle('POST', '/v1/register', null, {
    invite: relay.invite().invite, deviceToken: sampleFcmToken, transport: 'sms',
  }), err => err.status === 400 && err.code === 'invalid_transport');

  assert.throws(() => relay.handle('POST', '/v1/register', null, {
    invite: relay.invite().invite, deviceToken: 'short', transport: 'fcm',
  }), err => err.status === 400 && err.code === 'invalid_token');

  // 2. Register an APNs device (default transport) and pair a host.
  const apnsOwner = relay.handle('POST', '/v1/register', null, {
    invite: relay.invite().invite, deviceToken: sampleApnsToken,
  }).ownerToken;
  const apnsPair = relay.handle('POST', '/v1/pair', apnsOwner, { hostId: 'host-ios' }).pairingCode;
  const apnsHost = relay.handle('POST', '/v1/pair/exchange', null, { pairingCode: apnsPair }).hostToken;

  // 3. Register an FCM device and pair a host.
  const fcmOwner = relay.handle('POST', '/v1/register', null, {
    invite: relay.invite().invite, deviceToken: sampleFcmToken, transport: 'fcm',
  }).ownerToken;
  const fcmDeviceRow = relay.get('SELECT * FROM devices WHERE token=?', sampleFcmToken);
  assert.equal(fcmDeviceRow.transport, 'fcm');
  assert.equal(fcmDeviceRow.environment, 'sandbox');

  const fcmPair = relay.handle('POST', '/v1/pair', fcmOwner, { hostId: 'host-android' }).pairingCode;
  const fcmHost = relay.handle('POST', '/v1/pair/exchange', null, { pairingCode: fcmPair }).hostToken;

  // 4. Send events to both hosts: APNs goes to APNs, FCM goes to FCM with data-only + counts.
  relay.handle('POST', '/v1/events', apnsHost, {
    eventId: 'ios-evt-1', status: 'completed', category: 'task_complete', title: 'iOS done',
  });
  relay.handle('POST', '/v1/events', fcmHost, {
    eventId: 'and-evt-1',
    status: 'attention',
    category: 'question',
    e2e: sampleEnvelope,
    hostRef: sampleHostRef,
    silent: false,
    counts: sampleCounts.counts,
    totalCount: sampleCounts.totalCount,
  });

  // Also inject a synthetic live_only event for the FCM device to prove iOS Live Activity is skipped cleanly.
  const fcmHostRow = relay.get('SELECT key FROM hosts WHERE host=?', 'host-android');
  relay.run(
    `INSERT INTO events (host_key, event_id, device, host, status, created, expires, due, attempts, state, live_only)
     VALUES (?, 'and-la-skip', ?, 'host-android', 'completed', ?, ?, ?, 0, 'queued', 1)`,
    fcmHostRow.key, fcmDeviceRow.id, now, now + 300000, now,
  );

  for (let i = 0; i < 10 && await relay.tick(); i++);

  assert.equal(apnsPushes.length, 1);
  assert.equal(fcmRequests.length, 1);
  const fcmMsg = fcmRequests[0].body.message;
  assert.equal(fcmMsg.token, sampleFcmToken);
  assert.equal('notification' in fcmMsg, false);
  assert.equal(fcmMsg.android.priority, 'high');
  assert.equal(fcmMsg.data.event_id, 'and-evt-1');
  assert.equal(fcmMsg.data.host_id, 'host-android');
  assert.equal(fcmMsg.data.server_id, 'host-android');
  assert.deepEqual(JSON.parse(fcmMsg.data.e2e), sampleEnvelope);
  assert.deepEqual(JSON.parse(fcmMsg.data.counts_json), sampleCounts);
  assert.equal(relay.get('SELECT state FROM events WHERE event_id=?', 'and-la-skip').state, 'accepted');

  // 5. Token refresh via PUT /v1/device validates FCM token and rejects transport switch.
  assert.throws(() => relay.handle('PUT', '/v1/device', fcmOwner, {
    deviceToken: 'bad', transport: 'fcm',
  }), err => err.status === 400 && err.code === 'invalid_token');

  assert.throws(() => relay.handle('PUT', '/v1/device', fcmOwner, {
    deviceToken: sampleApnsToken, transport: 'apns',
  }), err => err.status === 409 && err.code === 'registration_conflict');

  relay.handle('PUT', '/v1/device', fcmOwner, { deviceToken: sampleFcmToken2 });
  assert.equal(relay.get('SELECT token FROM devices WHERE id=?', fcmDeviceRow.id).token, sampleFcmToken2);

  // 6. FCM UNREGISTERED (404) deactivates the FCM device.
  nextFcmResponse = () => jsonResponse(404, {
    error: {
      code: 404,
      status: 'NOT_FOUND',
      details: [{ errorCode: 'UNREGISTERED' }],
    },
  });
  relay.handle('POST', '/v1/events', fcmHost, { eventId: 'and-evt-dead', status: 'completed' });
  await relay.tick();

  assert.equal(relay.get('SELECT active FROM devices WHERE id=?', fcmDeviceRow.id).active, 0);
  const deadEvent = relay.get('SELECT state, apns_status, apns_reason FROM events WHERE event_id=?', 'and-evt-dead');
  assert.equal(deadEvent.state, 'failed');
  assert.equal(deadEvent.apns_status, 404);
  assert.equal(deadEvent.apns_reason, 'UNREGISTERED');
});

test('Relay without FCM credentials handles FCM devices cleanly with retryable unconfigured status', async t => {
  const relay = new Relay({
    path: ':memory:',
    now: () => clock,
    deliver: async () => ({ accepted: true, status: 200 }),
  });
  t.after(() => relay.close());

  const owner = relay.handle('POST', '/v1/register', null, {
    invite: relay.invite().invite, deviceToken: sampleFcmToken, transport: 'fcm',
  }).ownerToken;
  const pair = relay.handle('POST', '/v1/pair', owner, { hostId: 'host-android' }).pairingCode;
  const host = relay.handle('POST', '/v1/pair/exchange', null, { pairingCode: pair }).hostToken;

  relay.handle('POST', '/v1/events', host, { eventId: 'and-unconfigured', status: 'completed' });
  await relay.tick();

  const row = relay.get('SELECT state, attempts, apns_reason FROM events WHERE event_id=?', 'and-unconfigured');
  assert.equal(row.state, 'queued');
  assert.equal(row.attempts, 1);
  assert.equal(row.apns_reason, 'fcm_not_configured');
  assert.equal(relay.get('SELECT active FROM devices WHERE token=?', sampleFcmToken).active, 1);
});

test('ProRelay supports free-tier FCM registration, token update, and authorized FCM delivery', async t => {
  const ProRelay = withPro(Relay);
  const delivered = [];
  const relay = new ProRelay({
    db: nodeDatabase(':memory:'),
    now: () => clock,
    freeTier: true,
    publicRegistration: true,
    verification: {
      verify: async () => { throw new Error('should not call Apple verify on free tier'); },
      revalidate: async () => { throw new Error('should not call Apple revalidate on free tier'); },
    },
    deliver: async () => ({ accepted: true, status: 200 }),
    deliverFcm: async input => {
      delivered.push(input);
      return { ok: true, accepted: true, status: 200, permanent: false, retryable: false };
    },
  });
  t.after(() => relay.close());

  const ownerToken = Buffer.alloc(32, 9).toString('base64url');
  const reg = await relay.handle('POST', '/v1/register', null, {
    ownerToken,
    deviceToken: sampleFcmToken,
    transport: 'fcm',
  });
  assert.equal(reg.ownerToken, ownerToken);

  await relay.handle('PUT', '/v1/device', ownerToken, { deviceToken: sampleFcmToken2, transport: 'fcm' });
  const pair = await relay.handle('POST', '/v1/pair', ownerToken, { hostId: 'host-pro-and' });
  const host = await relay.handle('POST', '/v1/pair/exchange', null, { pairingCode: pair.pairingCode });
  await relay.handle('POST', '/v1/events', host.hostToken, { eventId: 'pro-and-1', status: 'completed' });
  await relay.tick();

  assert.equal(delivered.length, 1);
  assert.equal(delivered[0].device.transport, 'fcm');
  assert.equal(delivered[0].device.token, sampleFcmToken2);
  assert.equal(relay.get('SELECT state FROM events WHERE event_id=?', 'pro-and-1').state, 'accepted');
});
