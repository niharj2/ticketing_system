CREATE TABLE IF NOT EXISTS events (
    id        BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    name      TEXT    NOT NULL,
    strategy  TEXT    NOT NULL,
    capacity  INTEGER NOT NULL CHECK (capacity > 0),
    -- Tickets not yet sold. For REDIS events, reserved tickets still count as unsold here.
    available INTEGER NOT NULL,
    version   BIGINT  NOT NULL DEFAULT 0
);

-- bookings is the source of truth: oversold = count(bookings) - capacity.
CREATE TABLE IF NOT EXISTS bookings (
    id         UUID PRIMARY KEY DEFAULT gen_random_uuid(),
    event_id   BIGINT NOT NULL REFERENCES events (id),
    user_id    TEXT   NOT NULL,
    created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
    UNIQUE (event_id, user_id)
);

-- One row per checkout, written before any charge is attempted.
-- PENDING -> PAID, or PENDING -> CANCELLING -> CANCELLED. PAID always comes with a booking.
CREATE TABLE IF NOT EXISTS payments (
    id         UUID PRIMARY KEY DEFAULT gen_random_uuid(),
    event_id   BIGINT NOT NULL REFERENCES events (id),
    user_id    TEXT   NOT NULL,
    status     TEXT   NOT NULL DEFAULT 'PENDING'
               CHECK (status IN ('PENDING', 'PAID', 'CANCELLING', 'CANCELLED')),
    updated_at TIMESTAMPTZ NOT NULL DEFAULT now()
);
CREATE UNIQUE INDEX IF NOT EXISTS one_pending_payment ON payments (event_id, user_id)
    WHERE status = 'PENDING';
CREATE INDEX IF NOT EXISTS unfinished_payments ON payments (updated_at)
    WHERE status IN ('PENDING', 'CANCELLING');
