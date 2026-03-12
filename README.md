# pg_sats

A PostgreSQL extension that meters SQL queries in satoshis (Bitcoin Lightning micropayments).

Every query costs sats. No balance = no query (or graceful degradation).

## Install

```bash
make install    # requires pg_config in PATH
```

Add to `postgresql.conf`:

```
shared_preload_libraries = 'pg_sats'
```

Restart PostgreSQL, then:

```sql
CREATE EXTENSION pg_sats;
```

## Configuration (GUCs)

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `pg_sats.cost_per_query` | int | 1 | Sats charged per query (0 = free) |
| `pg_sats.enforce` | bool | false | Emit warnings when balance is low/zero |

```sql
SET pg_sats.cost_per_query = 5;
SET pg_sats.enforce = true;
```

## Usage

```sql
-- Fund an account
SELECT pg_sats.deposit('alice', 1000);

-- Check balance
SELECT pg_sats.balance('alice');

-- View history
SELECT * FROM pg_sats.history('alice');

-- Every query alice runs now costs 1 sat (default)
-- When enforce=true and balance hits 0:
--   NOTICE: [pg_sats] balance depleted for role "alice" — top up to continue
-- When balance goes negative:
--   WARNING: [pg_sats] role "alice" is 5 sats in the red
```

## How it works

1. `_PG_init` installs `ExecutorStart_hook` (DML) and `ProcessUtility_hook` (DDL/utility)
2. Each hook invocation calls `deduct_sats()` via SPI, which:
   - Decrements `pg_sats.balances` for the current role
   - Logs the query to `pg_sats.query_history`
3. If `pg_sats.enforce = true`, warnings are raised at zero/negative balance
4. Queries from the hook itself are skipped (re-entrancy guard)

## Architecture

```
┌──────────────┐    ┌──────────────────┐    ┌──────────────────┐
│  SQL Query   │───▶│  Executor Hook   │───▶│  deduct_sats()   │
│              │    │  (intercept)     │    │  via SPI         │
└──────────────┘    └──────────────────┘    └────────┬─────────┘
                                                     │
                                           ┌─────────▼─────────┐
                                           │ pg_sats.balances   │
                                           │ pg_sats.history    │
                                           └───────────────────┘
```

## License

MIT
