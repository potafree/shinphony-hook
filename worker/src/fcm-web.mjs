// FCM HTTP v1 from a Cloudflare Worker: WebCrypto RSASSA-PKCS1-v1_5 SHA-256
// OAuth2 assertion + fetch. Shared payload & caching logic: server/fcm-core.mjs.
import { createFcmClient, fcmAssertionInput, extractPkcs8Base64 } from '../../server/fcm-core.mjs';

const b64url = bytes => {
  const view = new Uint8Array(bytes);
  let binary = '';
  for (let i = 0; i < view.length; i++) binary += String.fromCharCode(view[i]);
  return btoa(binary).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
};

export async function webFcmAssertionJwt({ clientEmail, privateKey, tokenUri, now = Date.now() }) {
  const input = fcmAssertionInput({ clientEmail, tokenUri, now });
  const base64 = extractPkcs8Base64(privateKey);
  const der = Uint8Array.from(atob(base64), c => c.charCodeAt(0));
  const key = await crypto.subtle.importKey(
    'pkcs8',
    der,
    { name: 'RSASSA-PKCS1-v1_5', hash: 'SHA-256' },
    false,
    ['sign'],
  );
  if ((key.algorithm?.modulusLength ?? 0) < 2048) {
    throw new Error('FCM OAuth2 requires an RSA private key (>= 2048 bits)');
  }
  const signature = await crypto.subtle.sign(
    'RSASSA-PKCS1-v1_5',
    key,
    new TextEncoder().encode(input),
  );
  return `${input}.${b64url(signature)}`;
}

export function createWebFcmTransport(serviceAccount, {
  fetchFn = fetch,
  now = Date.now,
  refreshBufferMs = 300_000,
  timeoutMs = 10_000,
  maxDataBytes,
} = {}) {
  return createFcmClient({
    serviceAccount,
    signAssertion: webFcmAssertionJwt,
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
  const transport = client ?? createWebFcmTransport(serviceAccount, { fetchFn, now, refreshBufferMs, timeoutMs });
  return transport.deliver({ deviceToken, event, counts });
}
