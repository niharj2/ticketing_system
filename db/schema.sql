CREATE TABLE IF NOT EXISTS events (
    id        BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    name      TEXT    NOT NULL,
    strategy  TEXT    NOT NULL,
    capacity  INTEGER NOT NULL CHECK (capacity > 0),
    -- Not maintained for REDIS events, whose live count is in Redis.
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
