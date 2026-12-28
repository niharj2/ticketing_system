# Flash-sale ticketing

[![CI](https://github.com/niharj2/ticketing_system/actions/workflows/ci.yml/badge.svg)](https://github.com/niharj2/ticketing_system/actions/workflows/ci.yml)

A C++23 booking service for selling a limited number of tickets to far more buyers than there
are tickets. It compares four ways of not overselling, and builds a full checkout on one of them:
a ticket is reserved while its buyer pays, and goes back on sale if they don't.

| Strategy | How it claims a ticket |
|---|---|
| `NAIVE` | Read the count, then write it back. Broken on purpose. |
| `PESSIMISTIC` | `SELECT ... FOR UPDATE` on the event row |
| `OPTIMISTIC` | Version check on write, up to 10 attempts with jittered backoff |
| `REDIS` | Atomic Lua script reserves a ticket in Redis, then Postgres records the sale |

Built with Drogon (HTTP), libpqxx (Postgres), redis-plus-plus (Redis) and k6 (load).

## Results

10,000 users each send one request at the same moment for 500 tickets. Median of 5 runs,
without payment:

| Strategy | Booked | Oversold | Refused while contended | Requests/s | p50 | p99 |
|---|---|---|---|---|---|---|
| `NAIVE` | 9,980 | **9,480** | 0 | 2,349 | 2,221 ms | 3,959 ms |
| `PESSIMISTIC` | 500 | 0 | 0 | 6,410 | 969 ms | 1,432 ms |
| `OPTIMISTIC` | 500 | 0 | 15 | 11,723 | 637 ms | 737 ms |
| `REDIS` | 500 | 0 | 0 | 12,107 | 603 ms | 669 ms |

Booked and oversold are counted from the `bookings` table, not from HTTP responses.

How to read this:

- `NAIVE` is slow partly because it does about 20 times as many inserts. Its speed is not
  comparable with the others.
- 95% of requests lose, so the result mostly reflects how cheaply each strategy says "sold
  out". `PESSIMISTIC` takes the row lock even for that; `OPTIMISTIC` does a plain read; `REDIS`
  skips Postgres. A sale with more tickets per buyer could rank them differently.
- `OPTIMISTIC` gives up on some buyers after 10 conflicts, possibly while tickets remain.
- `OPTIMISTIC` and `REDIS` are too close to call: single runs overlap (9,434 to 12,626 and 9,285 to
  13,021 requests/s). `REDIS` never turns buyers away because of conflicts, and it can hold a ticket
  while someone pays.
- An earlier `REDIS` version, without expiring reservations or the final Postgres check, had a median
  of 16,000 requests/s. The drop may be the cost of those guarantees, but run-to-run noise is large.
- Everything, including the load generator, ran on one 14-core laptop in Docker with CPU limits
  (app 4, Postgres 3, Redis 1, k6 4). Compare the rows with each other; the absolute numbers do
  not predict production.

All runs are in [bench/results.csv](bench/results.csv).

## Checkout

Works on `REDIS` events. No real money: the payment company is a small program in this repo,
[src/fake_payments.cpp](src/fake_payments.cpp).

1. `POST /events/{id}/checkouts` reserves a ticket for 5 minutes and returns a `checkoutId`.
2. `POST /checkouts/{checkoutId}/pay` charges the card and sells the ticket.

| Pay response | Meaning |
|---|---|
| 201 `BOOKED` | Paid, and the ticket is theirs |
| 402 `DECLINED` | Still reserved; try another card |
| 410 `EXPIRED` | The reservation ran out; any charge is refunded |
| 409 `SOLD_OUT`, `ALREADY_BOOKED` | Not sold; any charge is refunded |
| 503 `PAYMENT_UNKNOWN` | The payment company didn't answer; still reserved, safe to retry |

What it guarantees, and how:

- **Never oversells.** Redis decides who may try to buy, but the sale only goes through if Postgres
  still has an unsold ticket. This holds even if the count in Redis is wrong.
- **Never charges twice.** Every attempt sends the same `checkoutId`, which the payment company
  charges at most once.
- **Never keeps money without giving a ticket.** Each checkout is recorded before any charge. It ends
  either `PAID`, saved together with the booking, or `CANCELLED` and refunded. A clean-up loop finishes
  any that were left halfway, once they are 2 minutes past the reservation time.
- **Abandoned tickets are resold.** Each new reservation first puts expired ones back on sale.

Try the failures by paying with the card `declined`, `slow` (answers after 10 seconds) or `lost`
(charges, then never answers). `curl localhost:8081/charges` shows who was charged or refunded.

## Run it

Only Docker is required, plus Python 3 for the benchmark.

```sh
docker compose up -d --build app payments     # API on localhost:8080
docker compose run --rm --build test          # integration tests
TSAN=ON docker compose run --rm --build test  # same tests under ThreadSanitizer
python3 bench/run.py                          # full benchmark
docker compose down -v                        # stop and delete data
```

```sh
curl localhost:8080/events -H 'Content-Type: application/json' \
  -d '{"name": "Concert", "capacity": 500, "strategy": "REDIS"}'       # {"id":1}
curl localhost:8080/events/1/bookings -H 'Content-Type: application/json' \
  -d '{"userId": "alice"}'
curl localhost:8080/events/1                                           # booked and oversold counts
curl localhost:8080/events/1/checkouts -H 'Content-Type: application/json' \
  -d '{"userId": "bob"}'                                               # {"checkoutId":"..."}
curl localhost:8080/checkouts/CHECKOUT_ID/pay -H 'Content-Type: application/json' \
  -d '{"card": "ok"}'
```

`/bookings` sells a ticket at once with no payment, and exists to compare the strategies. Set
`HOLD_SECONDS=20` when starting to see reservations expire quickly.

| Booking response | Meaning |
|---|---|
| 201 `BOOKED` | Ticket recorded in Postgres |
| 409 `SOLD_OUT`, `ALREADY_BOOKED` | No tickets left, or this user already has one |
| 503 `CONTENDED` | Optimistic retries ran out; safe to retry |

## Demo page

[web/index.html](web/index.html) sends 500 simulated buyers after 20 tickets, once with `NAIVE` and once
with `REDIS`, and replays both sales in slow motion. To run the page as it would be hosted:

```sh
cp deploy/.env.example deploy/.env            # then fill in POSTGRES_PASSWORD
docker build --target runtime -t ticketing-local .
IMAGE=ticketing-local docker compose --env-file deploy/.env -f compose.prod.yml up -d
```

Then open https://localhost and accept the warning about the local certificate. Only the page and
`POST /demo` are reachable; the rest of the API has no login, so it stays private.

## Design notes

- **Threads.** Drogon's event loops only parse HTTP. Blocking database work runs on 64 worker
  threads that share 20 Postgres connections. Payments have their own 16 threads, so a slow payment
  company cannot hold up reservations.
- **One strategy per event.** `REDIS` events keep their live count in Redis and the others keep it
  in Postgres. Mixing them on one event would let the two counts drift apart.
- **One ticket per user** is enforced by a unique constraint, so a client can safely retry.
- **The payment company is called with no database connection held**, so waiting for it cannot use
  up the pool.

## Limitations

- If Redis loses its data, `REDIS` events stop selling until the count is rebuilt, and nothing
  rebuilds it yet.
- The pretend payment company forgets its charges when restarted.
- Every ticket costs the same. There is no login, seat selection, waiting room or page for buying a ticket.
