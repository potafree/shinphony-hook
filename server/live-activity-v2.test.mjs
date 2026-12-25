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
});
