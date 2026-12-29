import test from 'node:test';
import assert from 'node:assert/strict';
import { generateKeyPairSync, verify } from 'node:crypto';
import { chmodSync, mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { DatabaseSync } from 'node:sqlite';
import { Relay, nodeDatabase, loadFcmServiceAccount } from './relay.mjs';
import { apnsDelivery, fcmDelivery } from './relay-core.mjs';
import { withPro } from './pro-relay-core.mjs';
import {
  TRANSPORTS,
  DEFAULT_TRANSPORT,
  DEFAULT_TOKEN_URI,
  E2E_DOMAIN,
  validFcmToken,
  parseServiceAccount,
  extractPkcs8Base64,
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
const { privateKey: rsaShortPrivateKey } = generateKeyPairSync('rsa', {
  modulusLength: 1024,
  privateKeyEncoding: { type: 'pkcs8', format: 'pem' },
  publicKeyEncoding: { type: 'spki', format: 'pem' },
});
const { privateKey: rsaPkcs1PrivateKey } = generateKeyPairSync('rsa', {
  modulusLength: 2048,
  privateKeyEncoding: { type: 'pkcs1', format: 'pem' },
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
  token_uri: DEFAULT_TOKEN_URI,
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
const expectedAad = Buffer.from(`shinphony-notify-v1${sampleHostRef}`, 'utf8').toString('base64url');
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
  assert.equal(E2E_DOMAIN, 'shinphony-notify-v1');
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

test('parseServiceAccount pins token_uri strictly to Google OAuth2 endpoint and validates fields', () => {
  const parsed = parseServiceAccount(JSON.stringify({
    project_id: 'example-proj-1234',
    client_email: 'relay@example-proj.test',
    private_key: rsaPrivateKey,
  }));
  assert.equal(parsed.projectId, 'example-proj-1234');
  assert.equal(parsed.clientEmail, 'relay@example-proj.test');
  assert.equal(parsed.privateKey, rsaPrivateKey);
  assert.equal(parsed.tokenUri, 'https://oauth2.googleapis.com/token');

  const explicit = parseServiceAccount(testServiceAccount);
  assert.equal(explicit.tokenUri, 'https://oauth2.googleapis.com/token');

  assert.throws(() => parseServiceAccount('not-json'));
  assert.throws(() => parseServiceAccount({ ...testServiceAccount, project_id: 'BAD_UPPER' }));
  assert.throws(() => parseServiceAccount({ ...testServiceAccount, project_id: 'abc' }));
  assert.throws(() => parseServiceAccount({ ...testServiceAccount, client_email: 'not-an-email' }));
  assert.throws(() => parseServiceAccount({ ...testServiceAccount, private_key: 'not-a-pem' }));
  assert.throws(() => parseServiceAccount({ ...testServiceAccount, private_key: rsaPkcs1PrivateKey }));

  // SSRF / signed-JWT exfiltration pin: reject any non-pinned token_uri.
  for (const badUri of [
    'http://oauth2.googleapis.com/token',
    'https://oauth2.example.invalid/token',
    'https://oauth2.googleapis.com/token?extra=1',
    'https://oauth2.googleapis.com/token#frag',
    'https://oauth2.googleapis.com/token/sub',
    `https://alice:pw${'@'}oauth2.googleapis.com/token`,
  ]) {
    assert.throws(() => parseServiceAccount({ ...testServiceAccount, token_uri: badUri }), `must reject ${badUri}`);
  }
});

test('extractPkcs8Base64 handles PEM preambles cleanly and rejects non-PKCS8 or multi-block PEMs', () => {
  const withPreamble = `Bag Attributes\n    friendlyName: fcm-relay\n${rsaPrivateKey}\n`;
  const b64 = extractPkcs8Base64(withPreamble);
  assert.equal(b64, extractPkcs8Base64(rsaPrivateKey));
  assert.throws(() => extractPkcs8Base64(rsaPkcs1PrivateKey));
  assert.throws(() => extractPkcs8Base64(`${rsaPrivateKey}\n${rsaPrivateKey}`));
});

test('fcmAssertionJwt and webFcmAssertionJwt sign RS256, handle PEM preambles, and reject <2048-bit RSA keys', async () => {
  const withPreamble = `Bag Attributes\n    friendlyName: test-key\n${rsaPrivateKey}`;
  const sa = parseServiceAccount({ ...testServiceAccount, private_key: withPreamble });

  const nodeJwt = fcmAssertionJwt({ ...sa, now: clock });
  const nodeParts = decodeJwtParts(nodeJwt);
  assert.deepEqual(nodeParts.header, { alg: 'RS256', typ: 'JWT' });
  assert.equal(nodeParts.payload.iss, sa.clientEmail);
  assert.equal(nodeParts.payload.scope, 'https://www.googleapis.com/auth/firebase.messaging');
  assert.equal(nodeParts.payload.aud, DEFAULT_TOKEN_URI);
  assert.equal(nodeParts.payload.iat, Math.floor(clock / 1000));
  assert.equal(nodeParts.payload.exp, Math.floor(clock / 1000) + 3600);
  assert.equal(verify('RSA-SHA256', Buffer.from(nodeParts.signingInput), rsaPublicKey, nodeParts.signature), true);

  const webJwt = await webFcmAssertionJwt({ ...sa, now: clock });
  const webParts = decodeJwtParts(webJwt);
  assert.deepEqual(webParts.header, { alg: 'RS256', typ: 'JWT' });
  assert.equal(webParts.payload.aud, DEFAULT_TOKEN_URI);
  assert.equal(verify('RSA-SHA256', Buffer.from(webParts.signingInput), rsaPublicKey, webParts.signature), true);

  // Reject non-RSA keys, short (<2048-bit) RSA keys, and non-pinned tokenUri.
  assert.throws(() => fcmAssertionJwt({ ...sa, privateKey: ecPrivateKey, now: clock }));
  assert.throws(() => fcmAssertionJwt({ ...sa, privateKey: rsaShortPrivateKey, now: clock }), /2048/);
  assert.throws(() => fcmAssertionJwt({ ...sa, tokenUri: 'https://oauth2.example.invalid/token', now: clock }));
  await assert.rejects(() => webFcmAssertionJwt({ ...sa, privateKey: rsaShortPrivateKey, now: clock }), /2048/);
  await assert.rejects(() => webFcmAssertionJwt({ ...sa, tokenUri: 'https://oauth2.example.invalid/token', now: clock }));
});

test('fcmNotificationRequest emits flat E2E wire fields (epk, n, ct, host_ref, aad) with zero plaintext', () => {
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
  assert.equal('e2e' in data, false, 'must emit flat fields, never double-JSON-encoded data.e2e');
  assert.equal(data.v, '1');
  assert.equal(data.epk, sampleEnvelope.epk);
  assert.equal(data.n, sampleEnvelope.n);
  assert.equal(data.ct, sampleEnvelope.ct);
  assert.equal(data.host_ref, sampleHostRef);
  assert.equal(data.aad, expectedAad);
  assert.equal(data.event_id, 'evt-sealed-1');
  assert.equal(data.host_id, 'host-1');
  assert.equal(data.server_id, 'host-1');
  assert.equal(data.status, 'attention');
  assert.equal(data.silent, '0');
  assert.equal(data.category, 'question');
  assert.deepEqual(JSON.parse(data.counts_json), sampleCounts);

  assert.equal(req.body.includes('TOP_SECRET_TITLE'), false);
  assert.equal(req.body.includes('TOP_SECRET_BODY'), false);
  assert.equal(req.body.includes('TOP_SECRET_PROJECT'), false);
  assert.equal('title' in data, false);
  assert.equal('body' in data, false);
});

test('fcmNotificationRequest fails closed when any E2E field is present without e2e (no plaintext fallback)', () => {
  for (const partial of [
    { hostRef: sampleHostRef },
    { liveLines: true },
    { routeE2E: sampleEnvelope },
  ]) {
    assert.throws(() => fcmNotificationRequest({
      deviceToken: sampleFcmToken,
      projectId: 'example-proj-1234',
      accessToken: 'ya29.test-access-token',
      event: {
        eventId: 'evt-failclosed',
        hostId: 'host-1',
        status: 'attention',
        details: { category: 'question', title: 'SECRET_TITLE', body: 'SECRET_BODY' },
        ...partial,
      },
    }), /invalid_e2e/);
  }
});

test('fcmNotificationRequest enforces 4096-byte UTF-8 cap on message.data (not token) and allows long valid tokens', () => {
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

  // Long valid FCM token (4096 bytes) + full sealed E2E data (<4096 bytes) MUST succeed
  // because FCM's 4096-byte cap is on message.data, not message.token!
  const longTokenReq = fcmNotificationRequest({
    deviceToken: 't'.repeat(4096),
    projectId: 'example-proj-1234',
    accessToken: 'ya29.test-access-token',
    event: {
      eventId: 'evt-long-tok',
      hostId: 'host-1',
      status: 'completed',
      e2e: {
        v: 1,
        epk: sampleEnvelope.epk,
        n: sampleEnvelope.n,
        ct: Buffer.alloc(1800, 5).toString('base64url'),
      },
      hostRef: sampleHostRef,
      details: { category: 'task_complete' },
    },
  });
  assert.equal(JSON.parse(longTokenReq.body).message.token.length, 4096);
  assert.ok(Buffer.byteLength(JSON.stringify(JSON.parse(longTokenReq.body).message.data), 'utf8') <= 4096);

  // Oversized message.data (>4096 UTF-8 bytes) throws with PAYLOAD_TOO_LARGE code.
  assert.throws(() => fcmNotificationRequest({
    deviceToken: sampleFcmToken,
    projectId: 'example-proj-1234',
    accessToken: 'ya29.test-access-token',
    maxDataBytes: 128,
    event: {
      eventId: 'evt-over-data-cap',
      hostId: 'host-1',
      status: 'completed',
      details: { category: 'task_complete', title: '界'.repeat(40), body: '界'.repeat(60) },
    },
  }), err => err.code === 'PAYLOAD_TOO_LARGE');

  assert.throws(() => fcmNotificationRequest({
    deviceToken: 'short',
    projectId: 'example-proj-1234',
    accessToken: 'ya29.test',
    event: { eventId: 'e1', hostId: 'h1', status: 'completed' },
  }));
});

test('classifyFcmError deactivates ONLY on UNREGISTERED, SENDER_ID_MISMATCH, or registration-token INVALID_ARGUMENT', () => {
  // 404 + UNREGISTERED -> invalidateDevice: true
  const unregistered = classifyFcmError(404, JSON.stringify({
    error: {
      code: 404,
      message: 'Requested entity was not found.',
      status: 'NOT_FOUND',
      details: [{ '@type': 'type.googleapis.com/google.firebase.fcm.v1.FcmError', errorCode: 'UNREGISTERED' }],
    },
  }));
  assert.equal(unregistered.permanent, true);
  assert.equal(unregistered.invalidateDevice, true);
  assert.equal(unregistered.retryable, false);
  assert.equal(unregistered.reason, 'UNREGISTERED');

  // Bare 404 WITHOUT UNREGISTERED -> permanent: true, invalidateDevice: false!
  const bare404 = classifyFcmError(404, JSON.stringify({
    error: { code: 404, message: 'Project not found.', status: 'NOT_FOUND' },
  }));
  assert.equal(bare404.permanent, true);
  assert.equal(bare404.invalidateDevice, false);
  assert.equal(bare404.retryable, false);
  assert.equal(bare404.reason, 'NOT_FOUND');

  // 400 INVALID_ARGUMENT with registration token message -> invalidateDevice: true
  const badRegTokenMsg = classifyFcmError(400, JSON.stringify({
    error: {
      code: 400,
      message: 'The registration token is not a valid FCM registration token',
      status: 'INVALID_ARGUMENT',
      details: [{ '@type': 'type.googleapis.com/google.firebase.fcm.v1.FcmError', errorCode: 'INVALID_ARGUMENT' }],
    },
  }));
  assert.equal(badRegTokenMsg.permanent, true);
  assert.equal(badRegTokenMsg.invalidateDevice, true);
  assert.equal(badRegTokenMsg.retryable, false);

  // 400 INVALID_ARGUMENT with fieldViolations for message.token -> invalidateDevice: true
  const badFieldViolation = classifyFcmError(400, JSON.stringify({
    error: {
      code: 400,
      message: 'Invalid argument',
      status: 'INVALID_ARGUMENT',
      details: [{
        '@type': 'type.googleapis.com/google.rpc.BadRequest',
        fieldViolations: [{ field: 'message.token', description: 'Invalid value' }],
      }],
    },
  }));
  assert.equal(badFieldViolation.permanent, true);
  assert.equal(badFieldViolation.invalidateDevice, true);
  assert.equal(badFieldViolation.retryable, false);

  // 400 INVALID_ARGUMENT with empty message or bare "token" unrelated to registration token -> invalidateDevice: false!
  for (const body of [
    { error: { code: 400, status: 'INVALID_ARGUMENT' } },
    { error: { code: 400, status: 'INVALID_ARGUMENT', message: 'Invalid JSON payload: unknown field token_ttl' } },
    { error: { code: 400, status: 'INVALID_ARGUMENT', message: 'Invalid TTL value' } },
  ]) {
    const res = classifyFcmError(400, JSON.stringify(body));
    assert.equal(res.permanent, true);
    assert.equal(res.invalidateDevice, false, `must NOT invalidate device for ${JSON.stringify(body)}`);
    assert.equal(res.retryable, false);
  }

  // 429 / 503 -> retryable
  const quota = classifyFcmError(429, JSON.stringify({
    error: { code: 429, status: 'RESOURCE_EXHAUSTED', details: [{ errorCode: 'QUOTA_EXCEEDED' }] },
  }));
  assert.equal(quota.permanent, false);
  assert.equal(quota.invalidateDevice, false);
  assert.equal(quota.retryable, true);
  assert.equal(quota.reason, 'QUOTA_EXCEEDED');

  const unavailable = classifyFcmError(503, JSON.stringify({ error: { code: 503, status: 'UNAVAILABLE' } }));
  assert.equal(unavailable.permanent, false);
  assert.equal(unavailable.invalidateDevice, false);
  assert.equal(unavailable.retryable, true);
});

test('FCM transport handles OAuth2 caching, single-flight, early refresh, 401 single retry, race-safe clearToken, failure recovery, and bounded stream reading', async () => {
  let now = clock;
  let oauthCalls = 0;
  let fcmCalls = 0;
  let releaseOAuth;
  const oauthGate = new Promise(resolve => { releaseOAuth = resolve; });

  const fetchFn = async (url, init) => {
    if (url === DEFAULT_TOKEN_URI) {
      const callNum = ++oauthCalls;
      const params = new URLSearchParams(init.body);
      assert.equal(params.get('grant_type'), 'urn:ietf:params:oauth:grant-type:jwt-bearer');
      const { signingInput, signature } = decodeJwtParts(params.get('assertion'));
      assert.equal(verify('RSA-SHA256', Buffer.from(signingInput), rsaPublicKey, signature), true);
      if (callNum === 1) await oauthGate;
      return jsonResponse(200, { access_token: `tok-${callNum}`, expires_in: 3600 });
    }
    fcmCalls++;
    return jsonResponse(200, { name: `projects/example-proj-1234/messages/${fcmCalls}` });
  };

  const client = createFcmTransport(testServiceAccount, { fetchFn, now: () => now });
  const payload = i => ({
    deviceToken: sampleFcmToken,
    event: { eventId: `evt-${i}`, hostId: 'host-1', status: 'completed' },
  });

  // Single-flight dedup.
  const pending = Promise.all([1, 2, 3, 4].map(i => client.deliver(payload(i))));
  releaseOAuth();
  const results = await pending;
  assert.equal(oauthCalls, 1);
  assert.equal(fcmCalls, 4);
  for (const r of results) assert.equal(r.ok, true);

  // Race-safe clearToken: clearing a stale token name MUST NOT wipe a newer cached token.
  client.clearToken('tok-stale-other');
  await client.deliver(payload(5));
  assert.equal(oauthCalls, 1);

  // Early refresh 5 minutes before expiry.
  now += 50 * 60 * 1000;
  await client.deliver(payload(6));
  assert.equal(oauthCalls, 1);
  now = clock + 55 * 60 * 1000 + 1000;
  await client.deliver(payload(7));
  assert.equal(oauthCalls, 2);

  // (a) 401 triggers exactly ONE immediate refresh + retry and succeeds.
  let retryOAuthCalls = 0;
  let retryFcmAuths = [];
  const retryClient = createFcmTransport(testServiceAccount, {
    now: () => clock,
    fetchFn: async (url, init) => {
      if (url === DEFAULT_TOKEN_URI) {
        retryOAuthCalls++;
        return jsonResponse(200, { access_token: `retry-tok-${retryOAuthCalls}`, expires_in: 3600 });
      }
      retryFcmAuths.push(init.headers.authorization);
      if (retryFcmAuths.length === 1) {
        return jsonResponse(401, { error: { code: 401, status: 'UNAUTHENTICATED' } });
      }
      return jsonResponse(200, { name: 'projects/example-proj-1234/messages/ok' });
    },
  });
  const retried = await retryClient.deliver(payload(8));
  assert.equal(retried.ok, true);
  assert.equal(retryOAuthCalls, 2);
  assert.deepEqual(retryFcmAuths, ['Bearer retry-tok-1', 'Bearer retry-tok-2']);

  // Consecutive 401 stops after at most one immediate refresh + retry.
  let double401OAuth = 0;
  let double401Fcm = 0;
  const double401Client = createFcmTransport(testServiceAccount, {
    now: () => clock,
    fetchFn: async url => {
      if (url === DEFAULT_TOKEN_URI) {
        double401OAuth++;
        return jsonResponse(200, { access_token: `d401-tok-${double401OAuth}`, expires_in: 3600 });
      }
      double401Fcm++;
      return jsonResponse(401, { error: { code: 401, status: 'UNAUTHENTICATED' } });
    },
  });
  const double401Res = await double401Client.deliver(payload(81));
  assert.equal(double401Res.ok, false);
  assert.equal(double401Res.status, 401);
  assert.equal(double401OAuth, 2);
  assert.equal(double401Fcm, 2);

  // (b) Failed OAuth2 fetch does NOT poison cache; next call recovers cleanly.
  let failOnceCalls = 0;
  const recoveryClient = createFcmTransport(testServiceAccount, {
    now: () => clock,
    fetchFn: async url => {
      if (url === DEFAULT_TOKEN_URI) {
        failOnceCalls++;
        if (failOnceCalls === 1) return jsonResponse(503, { error: 'temporarily_unavailable' });
        return jsonResponse(200, { access_token: 'recovered-tok', expires_in: 3600 });
      }
      return jsonResponse(200, { name: 'projects/example-proj-1234/messages/recovered' });
    },
  });
  await assert.rejects(() => recoveryClient.deliver(payload(9)), /503/);
  const recovered = await recoveryClient.deliver(payload(10));
  assert.equal(recovered.ok, true);
  assert.equal(failOnceCalls, 2);

  // (c) Multi-MB streaming response is capped at 16 KiB without draining entire stream.
  let pulledChunks = 0;
  const hugeStreamClient = createFcmTransport(testServiceAccount, {
    now: () => clock,
    fetchFn: async url => {
      if (url === DEFAULT_TOKEN_URI) return jsonResponse(200, { access_token: 'stream-tok', expires_in: 3600 });
      const stream = new ReadableStream({
        pull(controller) {
          pulledChunks++;
          if (pulledChunks > 500) { controller.close(); return; }
          controller.enqueue(new Uint8Array(8192).fill(65)); // 8 KiB per chunk (4 MiB total)
        },
      });
      return new Response(stream, { status: 500 });
    },
  });
  const cappedRes = await hugeStreamClient.deliver(payload(11));
  assert.equal(cappedRes.status, 500);
  assert.equal(cappedRes.retryable, true);
  assert.ok(pulledChunks <= 4, `expected bounded stream read <= 4 chunks, got ${pulledChunks}`);
});

test('deliverFcm and WebCrypto createWebFcmTransport deliver offline via injected fetch', async () => {
  const seen = [];
  const fetchFn = async (url, init) => {
    seen.push({ url, auth: init.headers?.authorization });
    if (url === DEFAULT_TOKEN_URI) {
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

  const webClient = createWebFcmTransport(testServiceAccount, { fetchFn, now: () => clock });
  const webRes = await webClient.deliver({
    deviceToken: sampleFcmToken,
    event: {
      eventId: 'evt-web',
      hostId: 'host-1',
      status: 'attention',
      e2e: sampleEnvelope,
      hostRef: sampleHostRef,
      details: { category: 'question' },
    },
  });
  assert.equal(webRes.ok, true);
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

test('Relay routes apns and fcm independently, rejects Live Activity for fcm, skips session_states, and handles errors safely', async t => {
  let now = clock;
  const apnsPushes = [];
  const fcmRequests = [];
  let nextFcmResponse = () => jsonResponse(200, { name: 'projects/example-proj-1234/messages/ok' });

  const fcmFetch = async (url, init) => {
    if (url === DEFAULT_TOKEN_URI) {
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

  const apnsOwner = relay.handle('POST', '/v1/register', null, {
    invite: relay.invite().invite, deviceToken: sampleApnsToken,
  }).ownerToken;
  const apnsPair = relay.handle('POST', '/v1/pair', apnsOwner, { hostId: 'host-ios' }).pairingCode;
  const apnsHost = relay.handle('POST', '/v1/pair/exchange', null, { pairingCode: apnsPair }).hostToken;

  const fcmOwner = relay.handle('POST', '/v1/register', null, {
    invite: relay.invite().invite, deviceToken: sampleFcmToken, transport: 'fcm',
  }).ownerToken;
  const fcmDeviceRow = relay.get('SELECT * FROM devices WHERE token=?', sampleFcmToken);
  const fcmPair = relay.handle('POST', '/v1/pair', fcmOwner, { hostId: 'host-android' }).pairingCode;
  const fcmHost = relay.handle('POST', '/v1/pair/exchange', null, { pairingCode: fcmPair }).hostToken;

  // Live Activity endpoints MUST reject FCM devices with 400.
  assert.throws(() => relay.handle('POST', '/v1/live-activity', fcmOwner, {
    hostId: 'host-android', activityId: 'act-1',
  }), err => err.status === 400);
  assert.throws(() => relay.handle('PUT', '/v1/live-activity/auto', fcmOwner, {
    hostId: 'host-android', enabled: true, hostName: 'Host', startToken: sampleApnsToken,
  }), err => err.status === 400);
  assert.throws(() => relay.handle('DELETE', '/v1/live-activity', fcmOwner, {
    activityId: 'act-1',
  }), err => err.status === 400);

  // Send sealed event (even with liveLines: true) + unsealed session event to FCM:
  // must NOT store session_states or plaintext liveLines details!
  relay.handle('POST', '/v1/events', apnsHost, {
    eventId: 'ios-evt-1', status: 'completed', category: 'task_complete', title: 'iOS done',
  });
  relay.handle('POST', '/v1/events', fcmHost, {
    eventId: 'and-evt-1',
    status: 'attention',
    category: 'question',
    e2e: sampleEnvelope,
    hostRef: sampleHostRef,
    liveLines: true,
    title: 'MUST_NOT_PERSIST',
    session: '1'.repeat(32),
    silent: false,
    counts: sampleCounts.counts,
    totalCount: sampleCounts.totalCount,
  });
  assert.equal(relay.get('SELECT count(*) n FROM session_states WHERE device=?', fcmDeviceRow.id).n, 0);
  const persistedEvent = relay.get('SELECT details_json, live_lines FROM events WHERE event_id=?', 'and-evt-1');
  assert.equal(persistedEvent.live_lines, 0);
  assert.equal(persistedEvent.details_json.includes('MUST_NOT_PERSIST'), false);

  for (let i = 0; i < 10 && await relay.tick(); i++);

  assert.equal(apnsPushes.length, 1);
  assert.equal(fcmRequests.length, 1);
  const fcmMsg = fcmRequests[0].body.message;
  assert.equal(fcmMsg.data.epk, sampleEnvelope.epk);
  assert.equal(fcmMsg.data.n, sampleEnvelope.n);
  assert.equal(fcmMsg.data.ct, sampleEnvelope.ct);
  assert.equal(fcmMsg.data.aad, expectedAad);
  assert.equal('e2e' in fcmMsg.data, false);
  assert.deepEqual(JSON.parse(fcmMsg.data.counts_json), sampleCounts);

  // Bare 404 (not UNREGISTERED) MUST fail event without deactivating device!
  nextFcmResponse = () => jsonResponse(404, { error: { code: 404, status: 'NOT_FOUND', message: 'Wrong project' } });
  relay.handle('POST', '/v1/events', fcmHost, { eventId: 'and-bare-404', status: 'completed' });
  await relay.tick();
  assert.equal(relay.get('SELECT active FROM devices WHERE id=?', fcmDeviceRow.id).active, 1);
  assert.equal(relay.get('SELECT state FROM events WHERE event_id=?', 'and-bare-404').state, 'failed');

  // Non-token 400 INVALID_ARGUMENT MUST fail event without deactivating device!
  nextFcmResponse = () => jsonResponse(400, { error: { code: 400, status: 'INVALID_ARGUMENT', message: 'Bad TTL' } });
  relay.handle('POST', '/v1/events', fcmHost, { eventId: 'and-bad-ttl', status: 'completed' });
  await relay.tick();
  assert.equal(relay.get('SELECT active FROM devices WHERE id=?', fcmDeviceRow.id).active, 1);
  assert.equal(relay.get('SELECT state FROM events WHERE event_id=?', 'and-bad-ttl').state, 'failed');

  // 404 UNREGISTERED DOES deactivate device!
  nextFcmResponse = () => jsonResponse(404, {
    error: { code: 404, status: 'NOT_FOUND', details: [{ errorCode: 'UNREGISTERED' }] },
  });
  relay.handle('POST', '/v1/events', fcmHost, { eventId: 'and-unreg', status: 'completed' });
  await relay.tick();
  assert.equal(relay.get('SELECT active FROM devices WHERE id=?', fcmDeviceRow.id).active, 0);
  const deadEvent = relay.get('SELECT state, apns_status, apns_reason FROM events WHERE event_id=?', 'and-unreg');
  assert.equal(deadEvent.state, 'failed');
  assert.equal(deadEvent.apns_status, 404);
  assert.equal(deadEvent.apns_reason, 'UNREGISTERED');
});

test('Relay fails oversized FCM payloads immediately (PAYLOAD_TOO_LARGE, non-retryable, device stays active)', async t => {
  // 2064 raw bytes -> 2752 base64url chars -> JSON envelope exceeds e2eMaxEnvelope (2800).
  const oversizedEnvelope = {
    v: 1,
    epk: sampleEnvelope.epk,
    n: sampleEnvelope.n,
    ct: Buffer.alloc(2064, 7).toString('base64url'),
  };
  const directClient = createFcmTransport(testServiceAccount, {
    now: () => clock,
    fetchFn: async url => {
      if (url === DEFAULT_TOKEN_URI) return jsonResponse(200, { access_token: 'tok-cap', expires_in: 3600 });
      throw new Error('FCM endpoint must not be called for oversized payload');
    },
  });
  const resTooBig = await directClient.deliver({
    deviceToken: sampleFcmToken,
    event: {
      eventId: 'evt-big',
      hostId: 'host-cap',
      status: 'completed',
      e2e: oversizedEnvelope,
      hostRef: sampleHostRef,
      details: { category: 'task_complete' },
    },
  });
  assert.equal(resTooBig.ok, false);
  assert.equal(resTooBig.status, 400);
  assert.equal(resTooBig.permanent, true);
  assert.equal(resTooBig.invalidateDevice, false);
  assert.equal(resTooBig.retryable, false);
  assert.equal(resTooBig.reason, 'PAYLOAD_TOO_LARGE');

  // Also test message.data byte cap directly through Relay.tick() end-to-end.
  const cappedClient = createFcmTransport(testServiceAccount, {
    now: () => clock,
    maxDataBytes: 128,
    fetchFn: async url => {
      if (url === DEFAULT_TOKEN_URI) return jsonResponse(200, { access_token: 'tok-cap-data', expires_in: 3600 });
      throw new Error('FCM endpoint must not be called for oversized message.data');
    },
  });
  const relay = new Relay({
    path: ':memory:',
    now: () => clock,
    deliver: async () => ({ accepted: true, status: 200 }),
    deliverFcm: fcmDelivery(cappedClient),
  });
  t.after(() => relay.close());
  const owner = relay.handle('POST', '/v1/register', null, {
    invite: relay.invite().invite, deviceToken: sampleFcmToken, transport: 'fcm',
  }).ownerToken;
  const pair = relay.handle('POST', '/v1/pair', owner, { hostId: 'host-cap' }).pairingCode;
  const host = relay.handle('POST', '/v1/pair/exchange', null, { pairingCode: pair }).hostToken;
  const hostRow = relay.get('SELECT key, device FROM hosts WHERE host=?', 'host-cap');

  relay.handle('POST', '/v1/events', host, {
    eventId: 'evt-too-big',
    status: 'completed',
    category: 'task_complete',
    title: '界'.repeat(40),
    body: '界'.repeat(60),
  });
  await relay.tick();
  const row = relay.get('SELECT state, attempts, apns_status, apns_reason FROM events WHERE event_id=?', 'evt-too-big');
  assert.equal(row.state, 'failed');
  assert.equal(row.attempts, 1);
  assert.equal(row.apns_status, 400);
  assert.equal(row.apns_reason, 'PAYLOAD_TOO_LARGE');
  assert.equal(relay.get('SELECT active FROM devices WHERE id=?', hostRow.device).active, 1);
});

test('loadFcmServiceAccount supports 0600-checked SHINPHONY_FCM_CONFIG and FCM_SERVICE_ACCOUNT_JSON fallback', t => {
  const dir = mkdtempSync(join(tmpdir(), 'shinphony-fcm-cfg-'));
  t.after(() => rmSync(dir, { recursive: true, force: true }));
  const cfgPath = join(dir, 'fcm.json');
  writeFileSync(cfgPath, JSON.stringify(testServiceAccount));

  chmodSync(cfgPath, 0o644);
  assert.throws(() => loadFcmServiceAccount({ SHINPHONY_FCM_CONFIG: cfgPath }), /0600/);

  chmodSync(cfgPath, 0o600);
  const fromFile = loadFcmServiceAccount({ SHINPHONY_FCM_CONFIG: cfgPath });
  assert.equal(fromFile.projectId, 'example-proj-1234');

  const fromEnv = loadFcmServiceAccount({ FCM_SERVICE_ACCOUNT_JSON: JSON.stringify(testServiceAccount) });
  assert.equal(fromEnv.projectId, 'example-proj-1234');

  assert.equal(loadFcmServiceAccount({}), undefined);
});

test('ProRelay supports free-tier FCM registration, rejects Live Activity, and authorizes FCM delivery', async t => {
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
  await assert.rejects(() => relay.handle('POST', '/v1/live-activity', ownerToken, {
    hostId: 'host-pro-and', activityId: 'act-pro',
  }), err => err.status === 400);

  await relay.handle('POST', '/v1/events', host.hostToken, { eventId: 'pro-and-1', status: 'completed' });
  await relay.tick();

  assert.equal(delivered.length, 1);
  assert.equal(delivered[0].device.transport, 'fcm');
  assert.equal(delivered[0].device.token, sampleFcmToken2);
  assert.equal(relay.get('SELECT state FROM events WHERE event_id=?', 'pro-and-1').state, 'accepted');
});
