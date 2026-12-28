# Flash-sale ticketing

A C++23 booking service that compares four ways of selling a limited number of tickets
to far more buyers than there are tickets.

| Strategy | How it claims a ticket |
|---|---|
| `NAIVE` | Read the count, then write it back. Broken on purpose. |
| `PESSIMISTIC` | `SELECT ... FOR UPDATE` on the event row |
| `OPTIMISTIC` | Version check on write, up to 10 attempts with jittered backoff |
| `REDIS` | Atomic Lua script in Redis, then an insert into Postgres |

Built with Drogon (HTTP), libpqxx (Postgres), redis-plus-plus (Redis) and k6 (load).

## Results

10,000 users each send one request at the same moment for 500 tickets. Median of 5 runs:

| Strategy | Booked | Oversold | Refused while contended | Requests/s | p50 | p99 |
|---|---|---|---|---|---|---|
| `NAIVE` | 9,979 | **9,479** | 0 | 2,322 | 2,246 ms | 4,051 ms |
| `PESSIMISTIC` | 500 | 0 | 0 | 6,317 | 877 ms | 1,338 ms |
| `OPTIMISTIC` | 500 | 0 | 25 | 11,962 | 555 ms | 731 ms |
| `REDIS` | 500 | 0 | 0 | 16,000 | 408 ms | 526 ms |

Booked and oversold are counted from the `bookings` table, not from HTTP responses.

How to read this:

- `NAIVE` is slow partly because it does about 20 times as many inserts. Its speed is not
  comparable with the others.
- 95% of requests lose, so the result mostly reflects how cheaply each strategy says "sold
  out". `PESSIMISTIC` takes the row lock even for that; `OPTIMISTIC` does a plain read; `REDIS`
  skips Postgres. A sale with more tickets per buyer could rank them differently.
- `OPTIMISTIC` gives up on some buyers after 10 conflicts, possibly while tickets remain.
- Everything, including the load generator, ran on one 14-core laptop in Docker with CPU limits
  (app 4, Postgres 3, Redis 1, k6 4). Compare the rows with each other; the absolute numbers do
  not predict production. Individual runs vary: one `REDIS` run had a p99 of 1,297 ms.

All runs are in [bench/results.csv](bench/results.csv).

## Run it

Only Docker is required, plus Python 3 for the benchmark.

```sh
docker compose up -d --build app              # API on localhost:8080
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
```

| Booking response | Meaning |
|---|---|
| 201 `BOOKED` | Ticket recorded in Postgres |
| 409 `SOLD_OUT`, `ALREADY_BOOKED` | No tickets left, or this user already has one |
| 503 `CONTENDED` | Optimistic retries ran out; safe to retry |

## Design notes

- **Threads.** Drogon's event loops only parse HTTP. Blocking database work runs on 64 worker
  threads that share 20 Postgres connections.
- **One strategy per event.** `REDIS` events keep their live count in Redis and the others keep it
  in Postgres. Mixing them on one event would let the two counts drift apart.
- **One ticket per user** is enforced by a unique constraint, so a client can safely retry.
- **Redis failures undersell rather than oversell.** A claimed ticket is returned only if the
  Postgres insert definitely did not happen. If the outcome is unknown, the ticket stays claimed.

## Limitations

- A crash between the Redis claim and the Postgres insert strands that ticket.
- If Redis loses its data, bookings for `REDIS` events fail until the count is rebuilt, and nothing
  rebuilds it yet. Redis restoring an old snapshot could oversell.
- There is no authentication, payment, seat selection or waiting room.
