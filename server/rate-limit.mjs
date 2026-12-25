// One wire contract for relay admission refusals. Exact deadlines use the
// admission clock; resource saturation and edge limits use advisory delays.
export function rateLimitError(code = 'rate_limit', { now = Date.now(), resetsAt, retryAfter } = {}) {
  const data = rateLimitData({ code, resetsAt, retryAfter: resetsAt === undefined ? retryAfter :
    Math.max(1, Math.ceil((resetsAt - now) / 1000)) });
  return Object.assign(new Error(code), { status: 429, code, reason: data.reason, retryAfter: data.retryAfter,
    ...(resetsAt === undefined ? {} : { resetsAt }) });
}

export function rateLimitData(error) {
  const code = error.code ?? 'rate_limit';
  const hint = code === 'verification_busy' ? 5 : code === 'invite_capacity' || code === 'ssh_pair_capacity' ? 30 : 60;
  return {
    error: code, reason: code === 'free_daily_limit' ? code : 'rate_limited',
    retryAfter: Number.isSafeInteger(error.retryAfter) && error.retryAfter > 0 ? error.retryAfter : hint,
    ...(Number.isSafeInteger(error.resetsAt) ? { resetsAt: error.resetsAt } : {}),
  };
}

export function rateLimitHeaders(data) {
  return { 'Retry-After': String(data.retryAfter), 'Cache-Control': 'no-store' };
}

export function rateLimitResponse(error) {
  const data = rateLimitData(error);
  return Response.json(data, { status: 429, headers: rateLimitHeaders(data) });
}
