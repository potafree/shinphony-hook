import test from 'node:test';
import assert from 'node:assert/strict';
import { Relay } from './relay.mjs';
import { apnsDelivery } from './relay-core.mjs';
import * as live from './live-activity.mjs';

const clock = 1800000000000;
const counts = { working: 1, attention: 1, failed: 1, completed: 1 };
const request = event => live.liveActivityRequest({ device: {}, activity: { token: 'a'.repeat(64), activity_id: 'a', expires: clock + 300000 }, event: { expires: clock + 300000, ...event }, jwt: 'j', now: clock });
function fixture(t) {
  let now = clock;
  const pushes = [];
  const relay = new Relay({ path: ':memory:', now: () => now,
    deliver: apnsDelivery({}, async r => { pushes.push(r); return { accepted: true, status: 200 }; }, () => now, async () => 'jwt') });
  t.after(() => relay.close());
  const owner = relay.handle('POST', '/v1/register', null, { invite: relay.invite().invite, deviceToken: 'a'.repeat(64) }).ownerToken;
  const pair = relay.handle('POST', '/v1/pair', owner, { hostId: 'host' }).pairingCode;
  const host = relay.handle('POST', '/v1/pair/exchange', null, { pairingCode: pair }).hostToken;
  const ticket = relay.handle('POST', '/v1/live-activity', owner, { hostId: 'host', activityId: 'activity' }).registrationToken;
  relay.handle('PUT', '/v1/live-activity/token', ticket, { activityId: 'activity', pushToken: 'b'.repeat(64) });
  const send = (eventId, details) => relay.handle('POST', '/v1/events', host, { eventId, status: 'completed', visibility: 'silent', ...details });
  return { relay, send, advance: ms => { now += ms; }, pushes: () => pushes.filter(p => p.headers['apns-push-type'] === 'liveactivity'),
    async drain() { for (let i = 0; i < 30 && await relay.tick(); i++); } };
}
test('v2 agents and failed session are represented in counts and items', t => {
  const f = fixture(t);
  f.send('one', { agent: 'pi', session: '1'.repeat(32), category: 'task_started', title: 'One' });
  f.send('two', { agent: 'omp', session: '2'.repeat(32), category: 'error', status: 'failed', title: 'Two' });
  const row = f.relay.get('SELECT * FROM events WHERE event_id=?', 'two');
  const agg = live.aggregate(f.relay, row.device, row.host, clock);
  assert.equal(f.relay.get('SELECT state FROM session_states WHERE session=?', '2'.repeat(32)).state, 'failed');
  const state = live.activityContent(row, clock / 1000, agg);
  assert.equal(state.counts.failed, 1);
  assert.equal(state.items[0].agent, 'omp');
  assert.equal(state.items[1].agent, 'pi');
});
test('private v2 state carries numeric counts without plaintext', () => {
  const state = live.privateActivityContent({ host_ref: 'a'.repeat(22), event_id: 'e', status: 'attention',
    counts_json: JSON.stringify({ counts, totalCount: 4 }),
    details_json: JSON.stringify({ category: 'question', title: 'Secret', agent: 'pi' }) }, clock / 1000);
  assert.deepEqual(state.counts, counts);
  assert.equal(state.totalCount, 4);
  assert.equal(state.category, 'question');
  for (const key of ['items', 'title', 'summary', 'agent', 'project', 'lines', 'session']) assert.ok(!(key in state));
});
test('stable slots, cross-band moves, and duplicate IDs', () => {
  const previous = [{ id: 'a', status: 'working', updatedAt: 1 }, { id: 'b', status: 'working', updatedAt: 2 }];
  const incoming = [{ ...previous[1], updatedAt: 5 }, { ...previous[0], updatedAt: 3 }, { id: 'c', status: 'working', updatedAt: 6 }];
  assert.deepEqual(live.stabilizeOrder(previous, incoming).map(i => i.id), ['a', 'b', 'c']);
  assert.deepEqual(live.stabilizeOrder(previous, [...incoming, { id: 'b', status: 'attention', updatedAt: 4 }]).map(i => i.id), ['b', 'a', 'c']);
});
test('two-hour staleness and relevance score', () => {
  for (const [status, category, score] of [['attention', 'question', 100], ['failed', 'error', 80], ['completed', 'task_started', 60], ['completed', 'task_complete', 20], ['completed', 'session_started', 5], ['completed', 'session_ended', 0]]) {
    const aps = JSON.parse(request({ status, details_json: JSON.stringify({ category }) }).body).aps;
    assert.equal(aps['stale-date'], aps.timestamp + 7200);
    assert.equal(aps['relevance-score'], score);
  }
});
test('v2 updates coalesce, identical streaming ticks skip, urgent state pushes immediately', async t => {
  const f = fixture(t);
  const e = (id, working, category = 'tool_running', status = 'completed', attention = 0) => f.send(id, { category, status, counts: { working, attention, failed: 0, completed: 0 }, totalCount: working + attention });
  e('initial', 1); await f.drain();
  assert.equal(f.pushes().length, 1);
  f.advance(1000); e('two', 2); await f.drain();
  f.advance(1000); e('three', 3); await f.drain();
  assert.equal(f.pushes().length, 1);
  f.advance(5000); await f.drain();
  assert.equal(f.pushes().length, 2);
  assert.equal(f.pushes().at(-1).headers['apns-priority'], '5');
  f.advance(1000); e('same', 3); await f.drain(); f.advance(5000); await f.drain();
  assert.equal(f.pushes().length, 2);
  e('urgent', 2, 'question', 'attention', 1); await f.drain();
  assert.equal(f.pushes().length, 3);
  assert.equal(f.pushes().at(-1).headers['apns-priority'], '10');
  f.advance(1000); e('resolved', 3); await f.drain();
  assert.equal(f.pushes().length, 4);
  assert.equal(f.pushes().at(-1).headers['apns-priority'], '10');
  f.advance(60000); e('refresh', 3); await f.drain();
  f.advance(5000); await f.drain();
  assert.equal(f.pushes().length, 5);
  f.advance(1000); e('end', 0, 'session_ended'); await f.drain();
  assert.equal(f.pushes().length, 6);
  assert.equal(f.pushes().at(-1).headers['apns-priority'], '10');
});

test('sealed v2 event persists only numeric host state and follows with no items', async t => {
  const f = fixture(t);
  const envelope = { v: 1, epk: Buffer.alloc(32).toString('base64url'), n: Buffer.alloc(12).toString('base64url'), ct: Buffer.alloc(32).toString('base64url') };
  const hostRef = Buffer.alloc(16).toString('base64url');
  f.send('private', { category: 'question', status: 'attention', hostRef, e2e: envelope, routeE2E: envelope, silent: true,
    agent: 'pi', title: 'Unreadable', session: '1'.repeat(32), project: 'Unreadable', counts, totalCount: 4 });
  assert.equal(f.relay.get('SELECT count(*) n FROM session_states').n, 0);
  const row = f.relay.get('SELECT * FROM events WHERE event_id=?', 'private');
  assert.deepEqual(JSON.parse(row.details_json), { category: 'question', visibility: 'silent' });
  assert.equal(row.context_json, null);
  await f.drain();
  const state = JSON.parse(f.pushes().at(-1).body).aps['content-state'];
  assert.deepEqual(Object.keys(state).sort(), ['category', 'counts', 'eventId', 'hostRef', 'route', 'status', 'totalCount', 'updatedAt']);
  assert.deepEqual(state.counts, counts);
  assert.deepEqual(state.route, envelope);
  assert.ok(!f.relay.get('SELECT last_content FROM live_activities').last_content.includes('Unreadable'));
});

test('both v2 fields must be bounded non-negative integers with consistent totals', t => {
  const f = fixture(t);
  for (const input of [{ counts }, { totalCount: 4 }, { counts, totalCount: 5 },
    { counts: { ...counts, working: -1 }, totalCount: 2 },
    { counts: { ...counts, title: 'bad' }, totalCount: 4 },
    { counts: { ...counts, working: 0.5 }, totalCount: 3.5 }]) {
    assert.throws(() => f.send('invalid', input), /invalid_fields/);
  }
  assert.equal(f.relay.get('SELECT count(*) n FROM events').n, 0);
});
test('CJK board trimming is deterministic and retains essential state for update and start', () => {
  const items = Array.from({ length: 4 }, (_, i) => ({ id: String(i).repeat(16), status: 'working', agent: 'pi',
    title: '界'.repeat(40), project: '界'.repeat(20), updatedAt: clock / 1000 }));
  const context = { title: '界'.repeat(40), parentTitle: '界'.repeat(40), session: '界'.repeat(26), window: '界'.repeat(26),
    preview: Array(4).fill('界'.repeat(58)).join('\n'), version: 1, agent: 'pi', multiplexer: 'hc', thread: 't'.repeat(64),
    route: 'e'.repeat(64), binary: 'a'.repeat(64), parent: 't1', space: '界'.repeat(26) };
  const route = { v: 1, epk: 'a'.repeat(43), n: 'a'.repeat(16), ct: 'a'.repeat(510) };
  assert.equal(Buffer.byteLength(JSON.stringify(route)), 600);
  const numeric = { counts: { working: 4, attention: 0, failed: 0, completed: 0 }, totalCount: 4 };
  const event = { status: 'completed', event_id: 'e'.repeat(64), host_ref: 'a'.repeat(22), live_lines: 1, route_json: JSON.stringify(route),
    context_json: JSON.stringify(context), details_json: JSON.stringify({ category: 'task_started', agent: 'pi',
      title: '界'.repeat(80), body: '界'.repeat(200), project: '界'.repeat(64) }), counts_json: JSON.stringify(numeric),
    aggregate: { items, running: items, attention: [], failed: [], completed: [] },
    expires: clock + 300000, start_json: JSON.stringify({ hostId: 'host', hostName: 'Host', ticket: 't'.repeat(43), prefix: '' }) };
  const input = { device: { start_token: 'a'.repeat(64) }, event, jwt: 'jwt', now: clock };
  for (const make of [() => request(event), () => live.startActivityRequest(input), () => live.liveActivityRequest({
    ...input, activity: { activity_id: 'a', token: 'a'.repeat(64), expires: clock + 300000 }, alert: true })]) {
    const { body } = make();
    assert.equal(body, make().body);
    assert.ok(Buffer.byteLength(body) <= 3800, Buffer.byteLength(body));
    const aps = JSON.parse(body).aps, state = aps['content-state'];
    assert.equal(aps['stale-date'], aps.timestamp + 7200);
    assert.equal(aps['relevance-score'], 60);
    assert.equal(state.lines, undefined);
    assert.equal(state.status, 'working');
    assert.equal(state.updatedAt, clock / 1000);
    assert.deepEqual(state.counts, numeric.counts);
    assert.equal(state.totalCount, 4);
    assert.equal(state.hostRef, event.host_ref);
    assert.deepEqual(state.route, route);
    assert.ok(state.items.length <= 4);
    for (const item of state.items) assert.ok([...item.title].length >= 16);
  }
  const question = '界'.repeat(200);
  const urgentEvent = { ...event, status: 'attention', details_json: JSON.stringify({ category: 'question', agent: 'pi',
    title: '界'.repeat(80), body: question, project: '界'.repeat(64) }),
    counts_json: JSON.stringify({ counts: { working: 3, attention: 1, failed: 0, completed: 0 }, totalCount: 4 }) };
  const urgent = live.liveActivityRequest({ ...input, event: urgentEvent, activity: { activity_id: 'a', token: 'a'.repeat(64),
    expires: clock + 300000 }, alert: true });
  assert.ok(Buffer.byteLength(urgent.body) <= 3800, Buffer.byteLength(urgent.body));
  assert.equal(JSON.parse(urgent.body).aps['content-state'].summary, question);
});
test('legacy hook event without counts still generates the original content fields', async t => {
  const f = fixture(t);
  f.send('legacy', { category: 'task_started', agent: 'codex', session: '1'.repeat(32), title: 'Build', project: 'Example' });
  await f.drain();
  const state = JSON.parse(f.pushes()[0].body).aps['content-state'];
  assert.equal(state.status, 'working');
  assert.equal(state.title, 'Build');
  assert.equal(state.agent, 'codex');
  assert.equal(state.project, 'Example');
  assert.equal(state.contextJSON, '');
  assert.equal(state.category, 'task_started');
});

test('a coalesced activity copy does not consume another event admission', async t => {
  const f = fixture(t);
  f.relay.freeEvent = () => true;
  f.relay.freeMinuteLimit = 3;
  const send = (id, working) => f.send(id, { category: 'tool_running', counts: { working, attention: 0, failed: 0, completed: 0 }, totalCount: working });
  send('first', 1);
  await f.drain();
  f.advance(1000);
  send('second', 2);
  await f.drain();
  assert.equal(f.relay.get('SELECT count(*) n FROM events WHERE live_only=3').n, 1);
  assert.equal(send('third', 3).accepted, true);
  assert.throws(() => send('blocked', 4), /rate_limit/);
});

test('v2 board delivery preserves the legacy selected session through lifecycle and coalescing', async t => {
  const f = fixture(t);
  const active = '1'.repeat(32), helper = '2'.repeat(32);
  const one = { working: 1, attention: 0, failed: 0, completed: 0 };
  const two = { ...one, working: 2 };
  const selected = () => f.relay.get('SELECT latest_event_id, shown_session FROM live_activities');
  f.send('idle', { category: 'session_started', agent: 'pi', session: active,
    counts: { ...one, working: 0 }, totalCount: 0 });
  assert.equal(selected().latest_event_id, null);
  f.send('main', { category: 'task_started', agent: 'pi', session: active, counts: one, totalCount: 1 });
  await f.drain();
  f.advance(1000);
  f.send('helper', { category: 'task_started', agent: 'omp', session: helper, counts: two, totalCount: 2 });
  assert.equal(selected().latest_event_id, 'helper');
  assert.equal(selected().shown_session, helper);
  f.advance(1000);
  assert.equal(f.send('main-end', { category: 'session_ended', agent: 'pi', session: active, counts: one, totalCount: 1 }).live, 'kept');
  assert.equal(selected().latest_event_id, 'helper');
  await f.drain();
  assert.equal(JSON.parse(f.pushes().at(-1).body).aps['content-state'].totalCount, 1);
  assert.equal(JSON.parse(f.pushes().at(-1).body).aps['content-state'].eventId, 'helper');
  assert.equal(selected().latest_event_id, 'helper');
});
