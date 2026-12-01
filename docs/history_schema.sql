-- ============================================================================
-- history_schema.sql — PostgreSQL CQRS Read/History Schema (Task 10.1)
--
-- Consumed asynchronously by HistoryStore worker batches.
-- Designed for fast per-user history and time-range analytical queries
-- without ever blocking the matching engine hot path.
-- ============================================================================

CREATE TABLE IF NOT EXISTS orders (
    order_id        BIGINT PRIMARY KEY,
    user_id         BIGINT NOT NULL,
    client_order_id BIGINT NOT NULL,
    side            SMALLINT NOT NULL,       -- 0=Buy, 1=Sell
    order_type      SMALLINT NOT NULL,       -- 0=Limit, 1=Market
    tif             SMALLINT NOT NULL,       -- 0=GTC, 1=IOC, 2=FOK
    price           BIGINT NOT NULL,
    quantity        BIGINT NOT NULL,
    filled_qty      BIGINT NOT NULL DEFAULT 0,
    status          SMALLINT NOT NULL,       -- 0=Accepted, 1=Partial, 2=Filled, 3=Cancelled
    created_at_ns   BIGINT NOT NULL,
    updated_at_ns   BIGINT NOT NULL,
    last_seq        BIGINT NOT NULL
);

-- Per-user order history (most recent first) and global time-range scans
CREATE INDEX IF NOT EXISTS idx_orders_user_time
    ON orders (user_id, created_at_ns DESC);

CREATE INDEX IF NOT EXISTS idx_orders_time
    ON orders (created_at_ns);

-- ----------------------------------------------------------------------------

CREATE TABLE IF NOT EXISTS trades (
    trade_id        BIGSERIAL PRIMARY KEY,
    seq             BIGINT NOT NULL UNIQUE,
    taker_order_id  BIGINT NOT NULL,
    maker_order_id  BIGINT NOT NULL,
    taker_user_id   BIGINT NOT NULL,
    maker_user_id   BIGINT NOT NULL,
    price           BIGINT NOT NULL,
    quantity        BIGINT NOT NULL,
    executed_at_ns  BIGINT NOT NULL
);

-- Time-range trade queries & per-user fill history (as taker or maker)
CREATE INDEX IF NOT EXISTS idx_trades_time
    ON trades (executed_at_ns);

CREATE INDEX IF NOT EXISTS idx_trades_taker_time
    ON trades (taker_user_id, executed_at_ns DESC);

CREATE INDEX IF NOT EXISTS idx_trades_maker_time
    ON trades (maker_user_id, executed_at_ns DESC);

-- ----------------------------------------------------------------------------

CREATE TABLE IF NOT EXISTS ledger_entries (
    entry_seq       BIGINT PRIMARY KEY,
    event_seq       BIGINT NOT NULL,
    debit_user      BIGINT NOT NULL,
    debit_bucket    SMALLINT NOT NULL,       -- 0=External, 1=Available, 2=Locked
    credit_user     BIGINT NOT NULL,
    credit_bucket   SMALLINT NOT NULL,
    asset           SMALLINT NOT NULL,       -- 0=Base, 1=Quote
    amount          BIGINT NOT NULL,
    order_id        BIGINT NOT NULL,
    op              SMALLINT NOT NULL,
    created_at_ns   BIGINT NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_ledger_debit_time
    ON ledger_entries (debit_user, created_at_ns DESC);

CREATE INDEX IF NOT EXISTS idx_ledger_credit_time
    ON ledger_entries (credit_user, created_at_ns DESC);

CREATE INDEX IF NOT EXISTS idx_ledger_time
    ON ledger_entries (created_at_ns);
