// Edge entry for notify.potafree.net: picks the lane from the URL prefix (as
// nginx did), applies the same body limits, and forwards to that lane's relay
// object with the prefix removed.
import { RelayObject } from './relay-object.mjs';
import { edgePreflight } from './edge-guard.mjs';
import { bodyLimit } from '../../server/body-limits.mjs';
export { RelayObject };

export default {
  async fetch(request, env) {
    const target = await edgePreflight(request, env);
    if (target instanceof Response) return target;
    if (target.admin) {
      const body = target.admin === 'import' ? await request.text() : undefined;
      if (body && body.length > 20_000_000) return Response.json({ error: 'body_too_large' }, { status: 413 });
      const stub = env.RELAY.get(env.RELAY.idFromName(target.lane));
      return stub.fetch(new Request(`https://relay/__${target.admin}`, { method: 'POST', body,
        headers: { 'x-shinphony-lane': target.lane, 'x-shinphony-admin': '1' } }));
    }
    const limit = bodyLimit(target.path);
    if (Number(request.headers.get('content-length') ?? 0) > limit) {
      return Response.json({ error: 'body_too_large' }, { status: 413 });
    }
    const body = request.method === 'GET' || request.method === 'HEAD' ? undefined : await request.arrayBuffer();
    if (body && body.byteLength > limit) return Response.json({ error: 'body_too_large' }, { status: 413 });
    const headers = new Headers();
    for (const name of ['authorization', 'content-type']) {
      const value = request.headers.get(name);
      if (value) headers.set(name, value);
    }
    headers.set('x-shinphony-lane', target.lane);
    const stub = env.RELAY.get(env.RELAY.idFromName(target.lane));
    return stub.fetch(new Request('https://relay' + target.path, { method: request.method, headers, body }));
  },
};
