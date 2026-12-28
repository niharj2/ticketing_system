// Every virtual user sends one booking request, all at once.
import http from 'k6/http';
import { Counter, Trend } from 'k6/metrics';

const VUS = Number(__ENV.VUS);
const URL = `http://app:8080/events/${__ENV.EVENT_ID}/bookings`;

export const options = {
  scenarios: {
    burst: { executor: 'per-vu-iterations', vus: VUS, iterations: 1, maxDuration: '2m' },
  },
  summaryTrendStats: ['min', 'med', 'p(95)', 'p(99)', 'max'],
};

const outcomes = {
  BOOKED: new Counter('out_BOOKED'),
  SOLD_OUT: new Counter('out_SOLD_OUT'),
  CONTENDED: new Counter('out_CONTENDED'),
  ERROR: new Counter('out_ERROR'),
};
// Wall time per request, including connection setup, which http_req_duration omits.
const latency = new Trend('latency');
const started = new Trend('started');
const finished = new Trend('finished');

export default function () {
  const t0 = Date.now();
  const res = http.post(URL, JSON.stringify({ userId: `user-${__VU}` }), {
    headers: { 'Content-Type': 'application/json' },
    timeout: '60s',
  });
  const t1 = Date.now();

  let status = 'ERROR';
  try {
    status = res.json('status');
  } catch (_) { /* no body: connection failure or timeout */ }
  (outcomes[status] || outcomes.ERROR).add(1);
  latency.add(t1 - t0);
  started.add(t0);
  finished.add(t1);
}

export function handleSummary(data) {
  const values = {};
  for (const [name, metric] of Object.entries(data.metrics)) values[name] = metric.values;
  return { stdout: `\nRESULT ${JSON.stringify(values)}\n` };
}
