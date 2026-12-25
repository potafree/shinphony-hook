// Optional v2 agent-event details (Moshi-style inbox categories). Bounded like
// Moshi's: up to 80 characters of the reply as title, 200 of the prompt as
// body, plus project/agent/session labels. Never paths, commands or PIDs.
export const categories = ['approval_required', 'question', 'task_complete', 'error',
  'session_started', 'session_ended', 'task_started', 'tool_running', 'tool_finished'];
export const agents = { codex: 'Codex', claude: 'Claude Code', dsh: 'DSH', agy: 'Antigravity', pi: 'Pi', omp: 'OMP' };
export const detailFields = ['category', 'agent', 'session', 'title', 'body', 'project', 'visibility'];

const unsafe = /[\u0000-\u0008\u000b-\u001f\u007f-\u009f‪-‮⁦-⁩]/u;
// A refusal names the field that failed (`details.<key>`, `e2e.<key>`); the
// code stays what old Hooks expect.
const refuse = (code, field) => { throw Object.assign(new Error(code), { field }); };
function text(value, chars, key, { multiline = false } = {}) {
  if (value === undefined) return undefined;
  if (typeof value !== 'string' || [...value].length > chars || Buffer.byteLength(value) > chars * 4 ||
      unsafe.test(value) || (!multiline && /[\n\t]/.test(value)) || value.split('\n').length > 6) refuse('invalid_details', `details.${key}`);
  return value.trim() || undefined;
}

export function agentDetails(body) {
  if (!detailFields.some(key => body[key] !== undefined)) return undefined;
  const d = {
    category: body.category, agent: body.agent, session: body.session,
    title: text(body.title, 80, 'title'), body: text(body.body, 200, 'body', { multiline: true }),
    project: text(body.project, 64, 'project'), visibility: body.visibility ?? 'banner',
  };
  if (d.category !== undefined && !categories.includes(d.category)) refuse('invalid_details', 'details.category');
  if (d.agent !== undefined && !Object.hasOwn(agents, d.agent)) refuse('invalid_details', 'details.agent');
  if (d.session !== undefined && !/^[a-f0-9]{32}$/.test(d.session)) refuse('invalid_details', 'details.session');
  if (!['banner', 'silent'].includes(d.visibility)) refuse('invalid_details', 'details.visibility');
  return Object.fromEntries(Object.entries(d).filter(([, v]) => v !== undefined));
}

// Private notifications (plan: Crypto). The relay never sees the text: it
// receives the category, an opaque hostRef and a sealed envelope that it only
// passes through to APNs. The envelope is bounded so one event stays one push.
export const e2eMaxEnvelope = 2800;
// The tap route is sealed on its own and rides in the Live Activity's content
// state, next to the state itself: a much smaller bound.
export const e2eMaxRouteEnvelope = 600;
const e2eKeys = ['v', 'epk', 'n', 'ct'];
const base64url = /^[A-Za-z0-9_-]+$/;
// One envelope shape, one bound: `limit` is the largest JSON form accepted.
const envelope = (value, limit, field) => {
  if (!value || typeof value !== 'object' || Array.isArray(value) || Object.keys(value).some(key => !e2eKeys.includes(key)) ||
      value.v !== 1 || e2eKeys.slice(1).some(key => typeof value[key] !== 'string' || value[key].length > 4096 || !base64url.test(value[key]))) {
    refuse('invalid_e2e', field);
  }
  const epk = Buffer.from(value.epk, 'base64url'), nonce = Buffer.from(value.n, 'base64url'), sealed = Buffer.from(value.ct, 'base64url');
  if (epk.length !== 32 || nonce.length !== 12 || sealed.length < 17 || sealed.length > 2064) refuse('invalid_e2e', field);
  if (Buffer.byteLength(JSON.stringify(value)) > limit) refuse('e2e_too_large', field);
  return value;
};
// A pairing's Live Activity choice: true means today's plaintext title and
// terminal lines travel for the Live Activity only. Notifications stay sealed.
export const e2ePayload = body => {
  if (body.e2e === undefined && body.hostRef === undefined && body.silent === undefined &&
      body.liveLines === undefined && body.routeE2E === undefined) return undefined;
  if (body.category === undefined) refuse('invalid_details', 'details.category');
  if (body.e2e === undefined) refuse('invalid_e2e', 'e2e.e2e');
  if (body.hostRef === undefined) refuse('invalid_e2e', 'e2e.hostRef');
  if (typeof body.hostRef !== 'string' || !/^[A-Za-z0-9_-]{22}$/.test(body.hostRef)) refuse('invalid_host_ref', 'e2e.hostRef');
  for (const flag of ['silent', 'liveLines']) {
    if (body[flag] !== undefined && typeof body[flag] !== 'boolean') refuse('invalid_e2e', `e2e.${flag}`);
  }
  const e2e = envelope(body.e2e, e2eMaxEnvelope, 'e2e.e2e');
  // Optional: a tap route the Live Activity can open. Absent when the event has
  // no context, or when the Hook could not seal it.
  const route = body.routeE2E === undefined ? undefined : envelope(body.routeE2E, e2eMaxRouteEnvelope, 'e2e.routeE2E');
  return { e2e, hostRef: body.hostRef, silent: body.silent === true, liveLines: body.liveLines === true,
    ...(route ? { route } : {}) };
};

// Both fields describe the same bounded snapshot. Zero is meaningful when the
// last tracked session ends. Old Hooks omit both fields.
export function activityCounts(body) {
  if (body.counts === undefined && body.totalCount === undefined) return undefined;
  const keys = ['working', 'attention', 'failed', 'completed'];
  const counts = body.counts;
  const valid = value => Number.isSafeInteger(value) && value >= 0 && value <= 1024;
  if (!counts || typeof counts !== 'object' || Array.isArray(counts) ||
      Object.keys(counts).length !== keys.length || !keys.every(key => Object.hasOwn(counts, key) && valid(counts[key]))) {
    refuse('invalid_fields', 'fields.counts');
  }
  if (!valid(body.totalCount) || keys.reduce((sum, key) => sum + counts[key], 0) !== body.totalCount) {
    refuse('invalid_fields', 'fields.totalCount');
  }
  return { counts: Object.fromEntries(keys.map(key => [key, counts[key]])), totalCount: body.totalCount };
}
