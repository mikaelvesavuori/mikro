// rss-bench k6 load — a loopback analog of the gateway-read arm.
//
//   MODE=bare k6 run tools/rss-bench/bench.js     # GET /
//   MODE=work k6 run tools/rss-bench/bench.js     # POST / (json churn)
//
// Env: VUS (default 100), DURATION (default 3m), TARGET_URL.
import http from 'k6/http';

export const options = {
  vus: Number(__ENV.VUS || 100),
  duration: __ENV.DURATION || '3m',
};

const URL = __ENV.TARGET_URL || 'http://127.0.0.1:18300/';
const MODE = __ENV.MODE || 'bare';

export default function () {
  if (MODE === 'work') {
    http.post(
      URL,
      JSON.stringify({ a: 1, b: 2, s: 'ok payload aaaa bbbb cccc' }),
      { headers: { 'Content-Type': 'application/json' } }
    );
  } else {
    http.get(URL);
  }
}
