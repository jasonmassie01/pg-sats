# pg_sats

**Pay-per-query metering for PostgreSQL, priced in satoshis.**

A PostgreSQL extension that charges every SQL query against a per-role satoshi balance. Fund accounts, track spending, and optionally enforce limits — all inside the database.

## Features

- Per-role sat balances with deposit and balance-check functions
- Automatic per-query cost deduction (DML and DDL/utility statements)
- Configurable cost per query (0-10,000 sats)
- Optional enforcement mode with warnings at zero/negative balance
- Full audit log of queries and costs
- Hook-based architecture with re-entrancy protection
- Zero external dependencies — pure PostgreSQL C extension

## Quick Start

```bash
# Build and install (requires pg_config in PATH)
make install

# Add to postgresql.conf
echo "shared_preload_libraries = 'pg_sats'" >> $(pg_config --sysconfdir)/postgresql.conf

# Restart PostgreSQL
pg_ctl restart

# Create the extension in your database
psql -c "CREATE EXTENSION pg_sats;"
```

```sql
-- Fund an account with 1000 sats
SELECT pg_sats.deposit('alice', 1000);

-- Check balance
SELECT pg_sats.balance('alice');
-- Returns: 1000

-- Alice runs queries... each costs 1 sat (default)
-- After 10 queries:
SELECT pg_sats.balance('alice');
-- Returns: 990

-- View spending history
SELECT * FROM pg_sats.history('alice');
```

## Installation

### Prerequisites

- PostgreSQL 14+ (with development headers)
- `pg_config` in your `PATH`
- C compiler (gcc or clang)

### Build from Source

```bash
git clone https://github.com/jasonmassie01/pg-sats-per-query.git
cd pg-sats-per-query
make
make install
```

### Enable the Extension

1. Add `pg_sats` to `shared_preload_libraries` in `postgresql.conf`:

   ```
   shared_preload_libraries = 'pg_sats'
   ```

2. Restart PostgreSQL (required for shared preload libraries):

   ```bash
   pg_ctl restart
   ```

3. Create the extension in each database where you want metering:

   ```sql
   CREATE EXTENSION pg_sats;
   ```

This creates the `pg_sats` schema containing the balance ledger, query history table, and SQL functions.

## Configuration

Both parameters are session-scoped (`PGC_USERSET`) and can be changed by any user with `SET`.

| Parameter | Type | Default | Range | Description |
|-----------|------|---------|-------|-------------|
| `pg_sats.cost_per_query` | integer | `1` | 0 - 10,000 | Satoshis charged per query. Set to `0` to disable metering. |
| `pg_sats.enforce` | boolean | `false` | — | When `true`, emits NOTICE at zero balance and WARNING when negative. |

```sql
-- Charge 5 sats per query
SET pg_sats.cost_per_query = 5;

-- Enable balance warnings
SET pg_sats.enforce = true;

-- Disable metering for this session
SET pg_sats.cost_per_query = 0;
```

## API Reference

All functions live in the `pg_sats` schema.

### `pg_sats.deposit(role text, amount_sats bigint) -> bigint`

Credits satoshis to a role's account. Creates the account if it doesn't exist (upsert). Returns the new balance.

```sql
SELECT pg_sats.deposit('bob', 500);
-- Returns: 500

SELECT pg_sats.deposit('bob', 200);
-- Returns: 700
```

- `amount_sats` must be positive (raises `ERROR` otherwise)
- Deposits are logged in `pg_sats.query_history` with `query_text = 'DEPOSIT'`

### `pg_sats.balance(role text) -> bigint`

Returns the current satoshi balance for a role. Returns `0` if no account exists.

```sql
SELECT pg_sats.balance('bob');
-- Returns: 697  (700 minus 3 queries)
```

### `pg_sats.history(role text) -> TABLE`

Returns the most recent query history for a role (up to 100 rows), ordered by timestamp descending.

| Column | Type | Description |
|--------|------|-------------|
| `ts` | `timestamptz` | When the query was executed |
| `cost_sats` | `integer` | Sats charged (negative for deposits) |
| `balance_after` | `bigint` | Balance after the transaction |
| `query_text` | `text` | `'(query)'` for queries, `'DEPOSIT'` for deposits |

```sql
SELECT * FROM pg_sats.history('bob');
```

## Schema

The extension creates two tables in the `pg_sats` schema:

### `pg_sats.balances`

Per-role balance ledger.

| Column | Type | Description |
|--------|------|-------------|
| `role_name` | `text` (PK) | PostgreSQL role name |
| `balance_sats` | `bigint` | Current balance in satoshis |
| `created_at` | `timestamptz` | Account creation time |
| `updated_at` | `timestamptz` | Last update time |

### `pg_sats.query_history`

Audit log of all metered queries and deposits.

| Column | Type | Description |
|--------|------|-------------|
| `id` | `bigserial` (PK) | Auto-incrementing ID |
| `role_name` | `text` | Role that ran the query |
| `cost_sats` | `integer` | Cost charged |
| `balance_after` | `bigint` | Balance after deduction |
| `query_text` | `text` | Description of the operation |
| `ts` | `timestamptz` | Timestamp |

Indexed on `(role_name, ts DESC)` for fast per-role lookups.

## How It Works

```
┌──────────────┐    ┌──────────────────┐    ┌──────────────────┐
│  SQL Query   │───>│  Executor Hook   │───>│  deduct_sats()   │
│  (any type)  │    │  (intercept)     │    │  via SPI         │
└──────────────┘    └──────────────────┘    └────────┬─────────┘
                                                     │
                                           ┌─────────v─────────┐
                                           │ pg_sats.balances   │
                                           │ pg_sats.history    │
                                           └───────────────────┘
```

1. **Hook installation** — `_PG_init` registers two PostgreSQL hooks:
   - `ExecutorStart_hook` intercepts DML (SELECT, INSERT, UPDATE, DELETE)
   - `ProcessUtility_hook` intercepts utility statements (CREATE, DROP, ALTER, etc.)

2. **Query interception** — When a query arrives, the hook calls `deduct_sats()` which uses SPI to:
   - `UPDATE pg_sats.balances SET balance_sats = balance_sats - cost ... RETURNING balance_sats`
   - `INSERT INTO pg_sats.query_history` to log the transaction

3. **Enforcement** — If `pg_sats.enforce = true`:
   - Balance hits 0: `NOTICE: [pg_sats] balance depleted for role "alice" — top up to continue`
   - Balance goes negative: `WARNING: [pg_sats] role "alice" is 5 sats in the red`

4. **Re-entrancy guard** — The hook's own SPI queries don't trigger further deductions (static `pg_sats_in_hook` flag prevents recursion).

5. **Hook chaining** — Previous hooks are saved and called after pg_sats processing, so multiple extensions can coexist.

## Example Session

```sql
-- Create the extension
CREATE EXTENSION pg_sats;

-- Fund the current user
SELECT pg_sats.deposit(current_user, 100);

-- Check balance
SELECT pg_sats.balance(current_user);

-- Run some queries (each costs 1 sat)
SELECT 1;
SELECT 2;
SELECT 3;

-- Balance decreases with each query
SELECT pg_sats.balance(current_user);

-- Bump cost and enable enforcement
SET pg_sats.cost_per_query = 10;
SET pg_sats.enforce = true;

-- Review spending
SELECT * FROM pg_sats.history(current_user);
```

## Use Cases

- **Pay-per-query database access** — Charge API consumers or tenants per query in a shared database
- **Query budgeting** — Give teams a query budget and track consumption
- **Cost awareness** — Make developers aware of their query volume during development
- **Usage metering** — Audit and bill based on actual database usage
- **Rate limiting (soft)** — Warn or alert when a role exceeds its query budget

## Limitations

- Balances are tracked in-database only — no Bitcoin/Lightning network integration (yet)
- Query text is logged generically as `'(query)'`, not the actual SQL statement
- Enforcement mode warns but does not block queries (graceful degradation)
- Cost is flat per query regardless of query complexity
- The `cost_per_query` GUC is session-scoped, so users can change their own rate

## Uninstalling

```sql
DROP EXTENSION pg_sats CASCADE;
```

Then remove `pg_sats` from `shared_preload_libraries` in `postgresql.conf` and restart PostgreSQL.

## Author

**Jason Massie** — [@jasonmassie01](https://github.com/jasonmassie01)

## License

[MIT](LICENSE)
