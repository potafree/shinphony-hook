// Route and rate-limit decisions run before allocating a Durable Object stub.
// Cloudflare Rate Limiting API: limit({ key }) returns { success }. A refusal
// has no precise reset timestamp, so the common response uses a 60s hint.
import { createHash, timingSafeEqual } from 'node:crypto';
import { rateLimitResponse } from '../../server/rate-limit.mjs';

export const LANES = {
  sandbox: { prefix: '', apns: 'sandbox', iap: 'sandbox', publicRegistration: false, reviewSandbox: false },
  testflight: { prefix: '/testflight', apns: 'production', iap: 'sandbox', publicRegistration: false, reviewSandbox: false },
  production: { prefix: '/production', apns: 'production', iap: 'production', publicRegistration: true, reviewSandbox: true },
};

const openRoutes = new Map([
  ['POST /v1/register', 'RL_REGISTER_IP'],
  ['POST /v1/pair/exchange', 'RL_PAIR_IP'],
  ['POST /v1/ssh-pair/create', 'RL_PAIR_IP'],
]);
const authenticatedRoutes = new Set([
  'PUT /v1/device', 'DELETE /v1/device', 'POST /v1/pair', 'POST /v1/hosts/revoke',
  'GET /v1/inventory', 'PUT /v1/inventory', 'POST /v1/events',
  'POST /v1/live-activity', 'DELETE /v1/live-activity',
  'PUT /v1/live-activity/auto', 'PUT /v1/live-activity/token',
  'POST /v1/ssh-pair/host', 'POST /v1/ssh-pair/phone',
]);
const digest = value => createHash('sha256').update(value);
const refusal = (status, error) => Response.json({ error }, { status, headers: { 'Cache-Control': 'no-store' } });

export function ipPrefix(address) {
  if (!address) return 'local';
  if (!address.includes(':')) return address;
  // URL canonicalizes the spelling including IPv4-embedded IPv6 addresses.
  let canonical;
  try { canonical = new URL(`http://[${address}]/`).hostname.slice(1, -1); }
  catch { return 'local'; }
  const [left, right] = canonical.split('::');
  const head = left ? left.split(':') : [];
  const tail = right ? right.split(':') : [];
  const groups = right === undefined ? head : [...head, ...Array(8 - head.length - tail.length).fill('0'), ...tail];
  return groups.slice(0, 4).map(group => group.padStart(4, '0')).join(':') + '::/64';
}

function route(pathname) {
  for (const [lane, { prefix }] of Object.entries(LANES)) {
    if (prefix && (pathname === prefix + '/health' || pathname.startsWith(prefix + '/v1/'))) {
      return { lane, path: pathname.slice(prefix.length) };
    }
  }
  if (pathname === '/health' || pathname.startsWith('/v1/')) return { lane: 'sandbox', path: pathname };
  return null;
}

async function allowed(env, name, key) {
  return !env[name] || (await env[name].limit({ key })).success;
}

export async function edgePreflight(request, env) {
  const pathname = new URL(request.url).pathname;
  const auth = request.headers.get('authorization') ?? '';
  const ip = ipPrefix(request.headers.get('cf-connecting-ip'));
  const admin = pathname.match(/^\/admin\/(sandbox|testflight|production)\/(invite|import|status|probe-verify)$/);
  if (admin) {
    if (request.method === 'POST' && typeof env.ADMIN_TOKEN === 'string' && env.ADMIN_TOKEN.length >= 32 &&
        timingSafeEqual(digest(auth).digest(), digest('Bearer ' + env.ADMIN_TOKEN).digest())) {
      return { lane: admin[1], admin: admin[2] };
    }
    if (!await allowed(env, 'RL_UNAUTH_IP', admin[1] + ':' + ip)) return rateLimitResponse({});
    return refusal(401, 'unauthorized');
  }

  const target = route(pathname);
  if (!target) return refusal(404, 'not_found');
  const { lane, path } = target;
  if (path === '/health' && request.method === 'GET') return Response.json({ ok: true });
  const routeKey = request.method + ' ' + path;
  const ipKey = lane + ':' + ip;
  const openLimit = openRoutes.get(routeKey);
  const authenticated = authenticatedRoutes.has(routeKey);
  if (!openLimit && !authenticated) {
    if (!await allowed(env, 'RL_UNAUTH_IP', ipKey)) return rateLimitResponse({});
    return refusal(404, 'not_found');
  }
  if (authenticated && !/^Bearer [A-Za-z0-9_-]{43}$/.test(auth)) {
    if (!await allowed(env, 'RL_UNAUTH_IP', ipKey)) return rateLimitResponse({});
    return refusal(401, 'unauthorized');
  }
  if (openLimit && !await allowed(env, openLimit, ipKey)) return rateLimitResponse({});
  if (authenticated && !await allowed(env, 'RL_EVENT_TOKEN', digest(lane + '\0' + auth.slice(7)).digest('hex'))) {
    return rateLimitResponse({});
  }
  // An already-throttled credential must not keep charging shared NAT budget.
  if (!await allowed(env, 'RL_IP_FLOOD', ipKey)) return rateLimitResponse({});
  return target;
}
