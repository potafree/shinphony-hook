// Node FCM HTTP v1 transport (node:crypto RS256 OAuth2 + fetch).
// Shared payload and error logic: server/fcm-core.mjs.
import { createFcmClient, fcmAssertionJwt } from './fcm-core.mjs';

export {
  TRANSPORTS,
  DEFAULT_TRANSPORT,
  FCM_SCOPE,
  DEFAULT_TOKEN_URI,
  FCM_ORIGIN,
  E2E_DOMAIN,
  validFcmToken,
  extractPkcs8Base64,
  parseServiceAccount,
  fcmAssertionJwt,
  fcmNotificationRequest,
  classifyFcmError,
} from './fcm-core.mjs';

export function createFcmTransport(serviceAccount, {
  fetchFn = fetch,
  now = Date.now,
  refreshBufferMs = 300_000,
  timeoutMs = 10_000,
  maxDataBytes,
} = {}) {
  return createFcmClient({
    serviceAccount,
    signAssertion: fcmAssertionJwt,
    fetchFn,
    now,
    refreshBufferMs,
    timeoutMs,
    maxDataBytes,
  });
}

export async function deliverFcm({
  serviceAccount,
  deviceToken,
  event,
  counts,
  fetchFn = fetch,
  now = Date.now,
  refreshBufferMs = 300_000,
  timeoutMs = 10_000,
  client,
} = {}) {
  const transport = client ?? createFcmTransport(serviceAccount, { fetchFn, now, refreshBufferMs, timeoutMs });
  return transport.deliver({ deviceToken, event, counts });
}
