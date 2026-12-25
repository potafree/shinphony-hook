// Bounded, versioned projection. Local socket paths, PIDs and commands are never
// accepted by the public relay. Task context includes bounded terminal text.
// parent/parentTitle/space name the hc conversation a helper belongs to; they
// are optional, so a helper without a live parent projects as it always did.
const optional = new Set(['preview', 'parentTitle', 'space']);
// Every agent the Hook routes (D11): the route is the same shape for all of them.
export const routedAgents = new Set(['codex', 'claude', 'dsh', 'agy', 'pi', 'omp']);
// A refusal names the field that failed (`context.<key>`), so the Hook can
// record why; the code stays `invalid_context` for old Hooks.
const refuse = key => { throw Object.assign(new Error('invalid_context'), { field: `context.${key}` }); };
export function taskContext(value) {
  if (value === undefined || value === null) return undefined;
  const keys = ['version', 'agent', 'thread', 'title', 'multiplexer', 'session', 'window', 'preview', 'route', 'binary',
    'parent', 'parentTitle', 'space'];
  if (typeof value !== 'object' || Array.isArray(value)) refuse('value');
  const unknown = Object.keys(value).find(k => !keys.includes(k));
  if (unknown !== undefined) refuse(/^[A-Za-z0-9_]{1,40}$/.test(unknown) ? unknown : 'unknown');
  if (value.version !== 1) refuse('version');
  if (!routedAgents.has(value.agent)) refuse('agent');
  if (!['tmux', 'hc'].includes(value.multiplexer)) refuse('multiplexer');
  for (const key of ['thread', 'route']) if (!/^[A-Za-z0-9_-]{1,64}$/.test(value[key] ?? '')) refuse(key);
  if (value.parent !== undefined && !/^t[0-9a-z]{1,32}$/.test(value.parent)) refuse('parent');
  if (!/^[a-f0-9]{64}$/.test(value.binary ?? '')) refuse('binary');
  for (const [key, limit] of [['title',120],['session',80],['window',80],['preview',700],['parentTitle',120],['space',80]]) {
    const text = value[key];
    if (text === undefined && optional.has(key)) continue;
    if (typeof text !== 'string' || Buffer.byteLength(text) > limit ||
        /[\u0000-\u0008\u000b-\u001f\u007f-\u009f\u202a-\u202e\u2066-\u2069]/u.test(text) ||
        (key !== 'preview' && /[\n\t]/.test(text)) || (key === 'preview' && text.split('\n').length > 6)) refuse(key);
  }
  return Object.fromEntries(keys.filter(k => value[k] !== undefined).map(k => [k,value[k]]));
}
