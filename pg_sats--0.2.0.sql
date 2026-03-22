-- pg_sats: meter SQL queries in satoshis
-- complain if script is sourced in psql, rather than via CREATE EXTENSION
\echo Use "CREATE EXTENSION pg_sats" to load this file. \quit

-- Schema is set via .control file (schema = pg_sats)

-- Balance ledger: one row per role
CREATE TABLE pg_sats.balances (
    role_name   text PRIMARY KEY,
    balance_sats bigint NOT NULL DEFAULT 0,
    created_at  timestamptz NOT NULL DEFAULT now(),
    updated_at  timestamptz NOT NULL DEFAULT now()
);

-- Query history / audit log
CREATE TABLE pg_sats.query_history (
    id           bigserial PRIMARY KEY,
    role_name    text NOT NULL,
    cost_sats    integer NOT NULL,
    balance_after bigint NOT NULL,
    query_text   text,
    ts           timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX ON pg_sats.query_history (role_name, ts DESC);

-- Deposit sats into a role's account
CREATE FUNCTION pg_sats.deposit(role text, amount_sats bigint)
RETURNS bigint
AS 'MODULE_PATHNAME', 'pg_sats_deposit'
LANGUAGE C VOLATILE STRICT;

COMMENT ON FUNCTION pg_sats.deposit(text, bigint)
IS 'Credit satoshis to a role account. Returns new balance.';

-- Check balance for a role
CREATE FUNCTION pg_sats.balance(role text)
RETURNS bigint
AS 'MODULE_PATHNAME', 'pg_sats_balance'
LANGUAGE C STABLE STRICT;

COMMENT ON FUNCTION pg_sats.balance(text)
IS 'Return current sat balance for a role.';

-- Query history for a role
CREATE FUNCTION pg_sats.history(role text)
RETURNS TABLE (
    ts           timestamptz,
    cost_sats    integer,
    balance_after bigint,
    query_text   text
)
AS 'MODULE_PATHNAME', 'pg_sats_history'
LANGUAGE C STABLE STRICT;

COMMENT ON FUNCTION pg_sats.history(text)
IS 'Return recent query history with sat costs for a role (max 100 rows).';
-- Upgrade pg_sats from 0.1.0 to 0.2.0

-- New table: invoices
CREATE TABLE pg_sats.invoices (
    payment_hash  text PRIMARY KEY,
    role_name     text NOT NULL,
    amount_sats   bigint NOT NULL,
    bolt11        text NOT NULL,
    status        text DEFAULT 'pending',  -- pending | settled | expired
    created_at    timestamptz DEFAULT now(),
    settled_at    timestamptz
);

CREATE INDEX ON pg_sats.invoices (role_name, status);

-- Function to generate an invoice
CREATE FUNCTION pg_sats.generate_invoice(role text, amount_sats bigint)
RETURNS text
AS 'MODULE_PATHNAME', 'pg_sats_generate_invoice'
LANGUAGE C VOLATILE STRICT;

COMMENT ON FUNCTION pg_sats.generate_invoice(text, bigint)
IS 'Generate a BOLT-11 invoice via Lightning node. Returns the invoice string.';
