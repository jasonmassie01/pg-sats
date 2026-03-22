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
