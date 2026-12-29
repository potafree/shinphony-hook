// FCM HTTP v1 payloads, OAuth2 JWT assertion (node:crypto) and error mapping.
// Platform reference: Firebase Cloud Messaging HTTP v1 API (projects.messages.send)
// and Google OAuth 2.0 for Server to Server Applications (RFC 7523).
// Zero filesystem or direct network I/O here; transports live in server/fcm.mjs
// and worker/src/fcm-web.mjs.
import { createPrivateKey, sign } from 'node:crypto';
import { taskContext } from './task-context.mjs';
import { clipText } from './display-text.mjs';
import { agentDetails, activityCounts, categories, e2ePayload } from './agent-event.mjs';

export const TRANSPORTS = Object.freeze(['apns', 'fcm']);
export const DEFAULT_TRANSPORT = 'apns';
export const FCM_SCOPE = 'https://www.googleapis.com/auth/firebase.messaging';
export const DEFAULT_TOKEN_URI = 'https://oauth2.googleapis.com/token';
export const FCM_ORIGIN = 'https://fcm.googleapis.com';

const PROJECT_ID_RE = /^[a-z0-9-]{4,64}$/;
const EMAIL_RE = /^[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}$/;
const FCM_TOKEN_RE = /^[A-Za-z0-9:_-]{32,4096}$/;
const EVENT_ID_RE = /^[a-zA-Z0-9_-]{1,64}$/;
const REASON_RE = /^[A-Z0-9_]{1,80}$/;

const states = {
  completed: 'Task completed',
  failed: 'Task failed',
  attention: 'Task needs your attention',
};

export function validFcmToken(token) {
  return typeof token === 'string' && FCM_TOKEN_RE.test(token);
}

function validateHttpsUri(uri, label) {
  if (typeof uri !== 'string' || uri.length === 0 || uri.length > 2048 || /[\s\r\n]/.test(uri)) {
    throw new Error(`Invalid ${label}`);
  }
  let parsed;
  try { parsed = new URL(uri); } catch { throw new Error(`Invalid ${label}`); }
  if (parsed.protocol !== 'https:' || !parsed.hostname || parsed.username || parsed.password) {
    throw new Error(`${label} must be an HTTPS URL`);
  }
  return parsed.toString();
}

function validatePkcs8Pem(pem) {
  if (typeof pem !== 'string') throw new Error('Invalid FCM private_key');
  const match = pem.match(/-----\s*BEGIN\s+([A-Z0-9 ]+?)\s*-----([\s\S]+?)-----\s*END\s+\1\s*-----/);
  if (!match || match[1] !== 'PRIVATE KEY') throw new Error('FCM private_key must be PEM PKCS#8');
  const body = match[2].replace(/\s+/g, '');
  if (body.length < 64 || !/^[A-Za-z0-9+/=]+$/.test(body)) {
    throw new Error('Invalid FCM private_key encoding');
  }
  return pem;
}

export function parseServiceAccount(jsonOrObj) {
  let obj = jsonOrObj;
  if (typeof jsonOrObj === 'string') {
    try { obj = JSON.parse(jsonOrObj); }
    catch { throw new Error('Invalid FCM service account JSON'); }
  }
  if (!obj || typeof obj !== 'object' || Array.isArray(obj)) {
    throw new Error('Invalid FCM service account');
  }
  const projectId = obj.project_id ?? obj.projectId;
  const clientEmail = obj.client_email ?? obj.clientEmail;
  const privateKey = obj.private_key ?? obj.privateKey;
  const rawTokenUri = obj.token_uri ?? obj.tokenUri;

  if (typeof projectId !== 'string' || !PROJECT_ID_RE.test(projectId)) {
    throw new Error('Invalid FCM project_id');
  }
  if (typeof clientEmail !== 'string' || clientEmail.length > 320 || !EMAIL_RE.test(clientEmail)) {
    throw new Error('Invalid FCM client_email');
  }
  validatePkcs8Pem(privateKey);
  const tokenUri = rawTokenUri === undefined || rawTokenUri === null || rawTokenUri === ''
    ? DEFAULT_TOKEN_URI
    : validateHttpsUri(rawTokenUri, 'FCM token_uri');

  return { projectId, clientEmail, privateKey, tokenUri };
}

export function fcmAssertionInput({ clientEmail, tokenUri = DEFAULT_TOKEN_URI, now = Date.now() }) {
  if (typeof clientEmail !== 'string' || clientEmail.length > 320 || !EMAIL_RE.test(clientEmail)) {
    throw new Error('Invalid FCM client_email');
  }
  const aud = validateHttpsUri(tokenUri, 'FCM token_uri');
  if (!Number.isFinite(now)) throw new Error('Invalid timestamp');
  const iat = Math.floor(now / 1000);
  const encode = value => Buffer.from(JSON.stringify(value)).toString('base64url');
  return `${encode({ alg: 'RS256', typ: 'JWT' })}.${encode({
    iss: clientEmail,
    scope: FCM_SCOPE,
    aud,
    iat,
    exp: iat + 3600,
  })}`;
}

export function fcmAssertionJwt({ clientEmail, privateKey, tokenUri = DEFAULT_TOKEN_URI, now = Date.now() }) {
  validatePkcs8Pem(privateKey);
  const input = fcmAssertionInput({ clientEmail, tokenUri, now });
  const key = createPrivateKey(privateKey);
  if (key.asymmetricKeyType !== 'rsa') {
    throw new Error('FCM OAuth2 requires an RSA private key');
  }
  const signature = sign('RSA-SHA256', Buffer.from(input), key).toString('base64url');
  return `${input}.${signature}`;
}

function normalizeCounts(counts) {
  if (counts === undefined || counts === null) return undefined;
  if (typeof counts !== 'object' || Array.isArray(counts)) throw new Error('Invalid counts');
  if ('counts' in counts || 'totalCount' in counts) {
    return activityCounts(counts);
  }
  const keys = ['working', 'attention', 'failed', 'completed'];
  const totalCount = keys.reduce((sum, k) => sum + (Number.isSafeInteger(counts[k]) ? counts[k] : -1), 0);
  return activityCounts({ counts, totalCount });
}

export function fcmNotificationRequest({ deviceToken, projectId, accessToken, event, counts, now = Date.now() }) {
  if (!validFcmToken(deviceToken)) throw new Error('Invalid FCM device token');
  if (typeof projectId !== 'string' || !PROJECT_ID_RE.test(projectId)) throw new Error('Invalid FCM projectId');
  if (typeof accessToken !== 'string' || accessToken.length === 0 || /[\s\r\n]/.test(accessToken)) {
    throw new Error('FCM access token required');
  }
  if (!event || !Object.hasOwn(states, event.status)) throw new Error('Invalid task status');
  for (const field of ['eventId', 'hostId']) {
    if (!EVENT_ID_RE.test(event[field] ?? '')) throw new Error(`Invalid ${field}`);
  }

  const context = taskContext(event.context);
  const details = event.details ? agentDetails(event.details) : undefined;
  const category = details?.category ?? event.category;
  if (category !== undefined && !categories.includes(category)) throw new Error('Invalid category');

  const sealed = event.e2e !== undefined
    ? e2ePayload({
      category,
      e2e: event.e2e,
      hostRef: event.hostRef,
      silent: event.silent,
      liveLines: event.liveLines,
      routeE2E: event.routeE2E,
    })
    : undefined;

  const data = {
    v: '1',
    event_id: event.eventId,
    host_id: event.hostId,
    server_id: event.hostId,
    status: event.status,
  };

  if (sealed) {
    // Sealed E2E envelope only: never include plaintext title, body or context.
    data.e2e = JSON.stringify(sealed.e2e);
    data.host_ref = sealed.hostRef;
    data.silent = sealed.silent ? '1' : '0';
    if (category) data.category = category;
  } else {
    const silent = details ? details.visibility === 'silent' : event.silent === true;
    let title;
    let body;
    if (context) {
      const conversation = clipText(context.parentTitle, 120);
      title = conversation || clipText(`${context.session} · Codex`, 120);
      body = clipText(states[event.status] + (context.preview ? `\n${context.preview}` : ''), 200);
    } else if (details) {
      title = clipText(details.title ?? states[event.status], 80);
      body = clipText(details.body ?? states[event.status], 200);
    } else {
      title = 'Shinphony';
      body = states[event.status];
    }
    data.title = title;
    data.body = body;
    data.silent = silent ? '1' : '0';
    if (category) data.category = category;
  }

  const normalizedCounts = normalizeCounts(counts);
  if (normalizedCounts) {
    data.counts_json = JSON.stringify(normalizedCounts);
  }

  for (const [key, value] of Object.entries(data)) {
    if (typeof value !== 'string') throw new Error(`FCM data.${key} must be a string`);
  }

  let ttl = '300s';
  if (Number.isSafeInteger(event.expires) && Number.isFinite(now)) {
    const remaining = Math.max(1, Math.min(300, Math.ceil((event.expires - now) / 1000)));
    ttl = `${remaining}s`;
  }

  // Data-only message (no notification block): Android always invokes
  // FirebaseMessagingService.onMessageReceived even in background / Doze.
  const body = JSON.stringify({
    message: {
      token: deviceToken,
      data,
      android: {
        priority: 'high',
        ttl,
      },
    },
  });
  if (Buffer.byteLength(body) > 4096) throw new Error('FCM notification payload too large');

  const path = `/v1/projects/${projectId}/messages:send`;
  return {
    url: FCM_ORIGIN + path,
    origin: FCM_ORIGIN,
    path,
    method: 'POST',
    headers: {
      authorization: `Bearer ${accessToken}`,
      'content-type': 'application/json',
    },
    body,
  };
}

export function classifyFcmError(status, responseBody) {
  let parsed;
  if (typeof responseBody === 'string' && responseBody.length > 0) {
    try { parsed = JSON.parse(responseBody); } catch { /* non-JSON body */ }
  } else if (responseBody && typeof responseBody === 'object') {
    parsed = responseBody;
  }

  const err = parsed?.error;
  const details = Array.isArray(err?.details) ? err.details : [];
  let fcmCode;
  for (const item of details) {
    if (typeof item?.errorCode === 'string' && REASON_RE.test(item.errorCode)) {
      fcmCode = item.errorCode;
      break;
    }
  }
  const grpcStatus = typeof err?.status === 'string' && REASON_RE.test(err.status) ? err.status : undefined;
  const message = typeof err?.message === 'string' ? err.message : '';

  if (status === 200) {
    return {
      ok: true,
      accepted: true,
      status,
      reason: undefined,
      permanent: false,
      invalidateDevice: false,
      retryable: false,
    };
  }
  if (status === 404 || fcmCode === 'UNREGISTERED') {
    const reason = fcmCode || 'UNREGISTERED';
    return {
      ok: false,
      accepted: false,
      status,
      reason,
      permanent: true,
      invalidateDevice: true,
      retryable: false,
    };
  }
  if (fcmCode === 'SENDER_ID_MISMATCH') {
    return {
      ok: false,
      accepted: false,
      status,
      reason: 'SENDER_ID_MISMATCH',
      permanent: true,
      invalidateDevice: true,
      retryable: false,
    };
  }
  if (status === 400 && (fcmCode === 'INVALID_ARGUMENT' || grpcStatus === 'INVALID_ARGUMENT')) {
    const invalidToken = !message || /token|registration/i.test(message);
    return {
      ok: false,
      accepted: false,
      status,
      reason: 'INVALID_ARGUMENT',
      permanent: invalidToken,
      invalidateDevice: invalidToken,
      retryable: false,
    };
  }
  if (status === 429 || status >= 500 || fcmCode === 'QUOTA_EXCEEDED' || fcmCode === 'UNAVAILABLE' || fcmCode === 'INTERNAL') {
    const reason = fcmCode || grpcStatus || (status === 429 ? 'QUOTA_EXCEEDED' : 'UNAVAILABLE');
    return {
      ok: false,
      accepted: false,
      status,
      reason,
      permanent: false,
      invalidateDevice: false,
      retryable: true,
    };
  }
  if (status === 401 || grpcStatus === 'UNAUTHENTICATED') {
    return {
      ok: false,
      accepted: false,
      status,
      reason: fcmCode || grpcStatus || 'UNAUTHENTICATED',
      permanent: false,
      invalidateDevice: false,
      retryable: true,
    };
  }
  return {
    ok: false,
    accepted: false,
    status,
    reason: fcmCode || grpcStatus || 'FCM_ERROR',
    permanent: false,
    invalidateDevice: false,
    retryable: false,
  };
}

// Shared OAuth2 token cache + HTTP v1 delivery client. Injects `signAssertion`
// (node:crypto or WebCrypto) and `fetchFn` so Node and Worker share identical
// caching, single-flight deduplication and error handling.
export function createFcmClient({
  serviceAccount,
  signAssertion = fcmAssertionJwt,
  fetchFn = fetch,
  now = Date.now,
  refreshBufferMs = 300_000,
  timeoutMs = 10_000,
}) {
  const sa = parseServiceAccount(serviceAccount);
  let cachedToken = null;
  let expiresAt = 0;
  let inFlight = null;

  const clearToken = () => {
    cachedToken = null;
    expiresAt = 0;
  };

  async function getAccessToken({ forceRefresh = false } = {}) {
    const current = now();
    if (!forceRefresh && cachedToken && current < expiresAt - refreshBufferMs) {
      return cachedToken;
    }
    if (inFlight) return inFlight;

    inFlight = (async () => {
      const issuedAt = now();
      const assertion = await signAssertion({
        clientEmail: sa.clientEmail,
        privateKey: sa.privateKey,
        tokenUri: sa.tokenUri,
        now: issuedAt,
      });
      const body = new URLSearchParams({
        grant_type: 'urn:ietf:params:oauth:grant-type:jwt-bearer',
        assertion,
      }).toString();

      const response = await fetchFn(sa.tokenUri, {
        method: 'POST',
        headers: { 'content-type': 'application/x-www-form-urlencoded' },
        body,
        redirect: 'manual',
        signal: AbortSignal.timeout(timeoutMs),
      });
      if (response.status >= 300 && response.status < 400) {
        throw new Error('Unexpected FCM OAuth2 redirect');
      }
      const raw = (await response.text()).slice(0, 8192);
      if (response.status !== 200) {
        throw new Error(`FCM OAuth2 token exchange failed (${response.status})`);
      }
      let data;
      try { data = JSON.parse(raw); } catch { throw new Error('Invalid FCM OAuth2 token response'); }
      if (typeof data?.access_token !== 'string' || data.access_token.length === 0) {
        throw new Error('Missing FCM OAuth2 access_token');
      }
      const expiresIn = Number.isFinite(data.expires_in) && data.expires_in > 0 ? data.expires_in : 3600;
      cachedToken = data.access_token;
      expiresAt = issuedAt + expiresIn * 1000;
      return cachedToken;
    })();

    try { return await inFlight; }
    finally { inFlight = null; }
  }

  async function send(request) {
    if (request.origin !== FCM_ORIGIN || !request.path?.startsWith('/v1/projects/')) {
      throw new Error('Non-FCM destination refused');
    }
    const response = await fetchFn(request.url, {
      method: request.method ?? 'POST',
      headers: request.headers,
      body: request.body,
      redirect: 'manual',
      signal: AbortSignal.timeout(timeoutMs),
    });
    if (response.status >= 300 && response.status < 400) {
      throw new Error('Unexpected FCM redirect');
    }
    const raw = (await response.text()).slice(0, 8192);
    if (response.status === 401) clearToken();
    return classifyFcmError(response.status, raw);
  }

  async function deliver({ deviceToken, event, counts }) {
    const accessToken = await getAccessToken();
    const request = fcmNotificationRequest({
      deviceToken,
      projectId: sa.projectId,
      accessToken,
      event,
      counts,
      now: now(),
    });
    return send(request);
  }

  return {
    projectId: sa.projectId,
    getAccessToken,
    clearToken,
    send,
    deliver,
  };
}
