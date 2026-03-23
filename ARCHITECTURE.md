# pg_sats Architecture

## Overview

pg_sats is a PostgreSQL extension that meters every SQL statement in
satoshis.  It installs two executor hooks, maintains per-role balances
and an audit log via SPI, and exposes three SQL-callable functions for
deposit, balance inquiry, and history.

All objects live in the `pg_sats` schema.  The extension is
non-relocatable so that hook code can reference table names with a
hard-coded schema prefix.

---

## Executor Hook Lifecycle

PostgreSQL exposes global function-pointer hooks that let extensions
intercept query execution.  pg_sats uses two of them:

### ExecutorStart hook

```
Client query
  │
  ▼
ExecutorStart_hook  ──►  pg_sats_ExecutorStart()
  │                          │
  │                          ├─ re-entrancy guard check
  │                          ├─ deduct_sats()  (SPI)
  │                          ├─ emit NOTICE / WARNING if enforcing
  │                          │
  │                          ▼
  │                     prev_ExecutorStart / standard_ExecutorStart
  │
  ▼
Normal executor pipeline continues
```

`pg_sats_ExecutorStart` fires for every DML statement (SELECT, INSERT,
UPDATE, DELETE).  It:

1. Checks the `pg_sats_in_hook` re-entrancy flag — if set, skips
   straight to the previous hook.
2. Verifies `pg_sats_cost_per_query > 0`.
3. Calls `deduct_sats()` to update `pg_sats.balances` and append a row
   to `pg_sats.query_history`.
4. If `pg_sats.enforce` is true and the balance is insufficient,
   raises `ERROR` to abort the query before it runs, and includes the
   pending BOLT-11 invoice in the error message so any external payer
   can settle it.  In soft mode (`enforce = false`) it emits NOTICE/WARNING
   but allows the query through.
5. Chains to `prev_ExecutorStart` (another extension's hook) or
   `standard_ExecutorStart` (the built-in path).

### ProcessUtility hook

```
Utility statement (CREATE, DROP, ALTER, GRANT, …)
  │
  ▼
ProcessUtility_hook  ──►  pg_sats_ProcessUtility()
  │                           │
  │                           ├─ same guard + deduct + enforce logic
  │                           │
  │                           ▼
  │                      prev_ProcessUtility / standard_ProcessUtility
```

ProcessUtility covers every statement that is *not* a plan-able query:
DDL, GRANT/REVOKE, COPY, EXPLAIN, SET, etc.  The deduction logic is
identical to ExecutorStart.

### Hook installation and removal

In `_PG_init()`:

```c
prev_ExecutorStart  = ExecutorStart_hook;
ExecutorStart_hook  = pg_sats_ExecutorStart;

prev_ProcessUtility = ProcessUtility_hook;
ProcessUtility_hook = pg_sats_ProcessUtility;
```

Saving the previous pointer before overwriting it is the standard
PostgreSQL hook-chaining pattern.  It lets multiple extensions coexist
(e.g., pg_stat_statements + pg_sats) without conflict.

`_PG_fini()` restores both pointers, although PostgreSQL rarely calls
this function in practice.

---

## SPI Re-entrancy Guard

### The problem

`deduct_sats()` runs its own SQL via SPI:

```sql
UPDATE pg_sats.balances SET balance_sats = balance_sats - $cost …
INSERT INTO pg_sats.query_history (…) VALUES (…)
```

These internal statements pass through the same hook pipeline.  Without
protection, the UPDATE would trigger another call to
`pg_sats_ExecutorStart`, which would call `deduct_sats()` again, which
would run another UPDATE, ad infinitum — a stack overflow.

### The solution

A single static boolean acts as the guard:

```c
static bool pg_sats_in_hook = false;

static int64
deduct_sats(const char *role, int cost, const char *query_tag)
{
    if (pg_sats_in_hook)       /* already inside our own SPI work */
        return 0;

    pg_sats_in_hook = true;
    /* … SPI_connect / queries / SPI_finish … */
    pg_sats_in_hook = false;

    return new_balance;
}
```

Both hooks also check the flag before calling `deduct_sats()`:

```c
if (!pg_sats_in_hook && pg_sats_cost_per_query > 0)
    /* proceed with deduction */
```

This ensures that any SQL issued by `deduct_sats()` itself is invisible
to the metering logic.

### Why a simple boolean is enough

PostgreSQL backends are single-threaded.  There is no concurrent access
to the flag within a single backend, so no locking is needed.  The flag
is reset in all code paths (success and early-return on SPI error).

---

## Why This Approach

### vs. Row-Level Security (RLS) policies

RLS can gate access to individual rows, but it cannot:

- **Count** queries or maintain running totals.  RLS predicates are
  pure boolean filters with no side-effect channel.
- **Meter utility statements** (DDL, GRANT, SET).  RLS only applies to
  table DML.
- **Provide an audit trail** without a separate trigger, which would
  itself need re-entrancy protection.

pg_sats needs side-effecting accounting (UPDATE a balance, INSERT a log
row) on every statement.  Hooks are the only PostgreSQL mechanism that
fires unconditionally at the right granularity.

### vs. Connection-pooler metering (PgBouncer, Odyssey)

A pooler sits outside PostgreSQL and sees connections, not individual
statements (unless configured for statement-level pooling, which has its
own trade-offs).  Metering at the pooler layer:

- **Cannot distinguish** between different roles sharing a pooled
  connection.
- **Cannot read** `pg_sats.balances` without a round-trip query of its
  own.
- **Adds latency** on the network path for every metered check.
- **Fragments state**: balance data lives in the database, but
  enforcement lives in a different process on a different host.

By running inside the backend, pg_sats has zero-latency access to
session state (`GetUserNameFromId`), can issue SPI queries that
participate in the backend's transaction, and keeps all metering state
in one place.

### vs. Statement-level triggers

PostgreSQL has no "on every statement" trigger.  Table-level triggers
fire per-row or per-statement only on the tables they are attached to.
Covering all tables requires a trigger on each one, plus separate
handling for DDL (event triggers).  Hooks are simpler and automatically
cover every statement type.

---

## Design Decisions and Trade-offs

| Decision | Rationale | Trade-off |
|---|---|---|
| **Flat cost per query** | Simplicity; no need to parse query plans or estimate I/O. | A trivial `SELECT 1` costs the same as a full-table scan. |
| **Hard block in enforce mode** | `enforce = true` raises `ERROR` before the query runs; `enforce = false` (default) warns only. | Applications must handle the error and prompt for payment. |
| **PGC_USERSET scope for GUCs** | Lets each session override cost/enforce without superuser. | A user could `SET pg_sats.cost_per_query = 0` to bypass metering.  Production deployments should use `ALTER ROLE … SET` or restrict with `pg_sats.enforce` at a higher context. |
| **`snprintf` for query building** | Keeps the code self-contained with no external dependencies. | Role names and query text are interpolated directly.  This is acceptable for internal bookkeeping tables but would be a risk if exposed to untrusted input.  Parameterized queries via `SPI_execute_with_args` would be safer. |
| **100-row limit in history** | Prevents a single `pg_sats.history()` call from returning millions of rows. | Users with long histories need direct queries against `pg_sats.query_history`. |
| **Non-relocatable schema** | Hard-coded `pg_sats.` prefix in SPI queries.  Simpler code. | Cannot install into a different schema without editing the source. |

---

## How to Extend the Extension

### Adding a new hook

PostgreSQL exposes several other hooks.  To meter COPY operations
separately, for example:

1. Declare a `prev_` pointer and a handler function:

   ```c
   static ExecutorEnd_hook_type prev_ExecutorEnd = NULL;

   static void
   pg_sats_ExecutorEnd(QueryDesc *queryDesc)
   {
       /* custom logic here */
       if (prev_ExecutorEnd)
           prev_ExecutorEnd(queryDesc);
       else
           standard_ExecutorEnd(queryDesc);
   }
   ```

2. Install/restore it in `_PG_init()` / `_PG_fini()`.

3. Use the same `pg_sats_in_hook` guard if the hook issues SPI queries.

### Per-table pricing

To charge different rates depending on which tables a query touches:

1. Add a `pg_sats.table_costs` configuration table:

   ```sql
   CREATE TABLE pg_sats.table_costs (
       schema_name text,
       table_name  text,
       cost_sats   integer NOT NULL DEFAULT 1,
       PRIMARY KEY (schema_name, table_name)
   );
   ```

2. In the ExecutorStart hook, walk `queryDesc->plannedstmt->rtable`
   (the range table) to extract referenced relation OIDs.

3. Look up each OID's cost in `pg_sats.table_costs` (cache this in a
   hash table to avoid repeated SPI calls).

4. Sum the costs and pass the total to `deduct_sats()`.

### Adding a new GUC

1. Declare a static variable for the value.
2. Call `DefineCustomIntGUC` / `DefineCustomBoolGUC` /
   `DefineCustomStringGUC` in `_PG_init()`.
3. Reference the variable in hook or function code.

Example — a `pg_sats.max_history_rows` GUC:

```c
static int pg_sats_max_history_rows = 100;

DefineCustomIntVariable(
    "pg_sats.max_history_rows",
    "Maximum rows returned by pg_sats.history()",
    NULL,
    &pg_sats_max_history_rows,
    100, 1, 10000,
    PGC_USERSET, 0,
    NULL, NULL, NULL);
```

---

## v2 Lightning Integration Plan

### Goal

Replace the manual `pg_sats.deposit()` call with real Lightning Network
payments.  Users pay a BOLT-11 invoice; the extension credits their
balance automatically once the payment settles.

### Architecture

```
┌────────────────────┐         gRPC / REST
│  PostgreSQL backend│◄───────────────────────►  LND or CLN node
│                    │                            (localhost or remote)
│  ┌──────────────┐  │
│  │ bg worker    │──┼──►  poll invoices
│  │ (pg_sats_ln) │  │     settle → deposit()
│  └──────────────┘  │
│                    │
│  ┌──────────────┐  │
│  │ pg_sats_     │  │     generate_invoice(role, amount)
│  │ invoice()    │──┼──►  calls LND/CLN AddInvoice via gRPC
│  └──────────────┘  │
└────────────────────┘
```

### Components

1. **Background worker (`pg_sats_ln`)**
   - Registered via `RegisterBackgroundWorker()` in `_PG_init()`.
   - Polls the Lightning node every N seconds for settled invoices
     (LND: `SubscribeInvoices` stream; CLN: `waitanyinvoice`).
   - On settlement, calls `pg_sats.deposit(role, amount_sats)` via SPI.

2. **`pg_sats.generate_invoice(role text, amount_sats bigint)`**
   - SQL-callable function that creates a BOLT-11 invoice on the
     Lightning node.
   - Stores the payment hash in a new `pg_sats.invoices` table.
   - Returns the invoice (payment request string) to the caller.

3. **New GUCs**
   - `pg_sats.ln_node_address` — gRPC endpoint (default `localhost:10009`).
   - `pg_sats.ln_macaroon_path` — path to the admin/invoice macaroon.
   - `pg_sats.ln_tls_cert_path` — path to the node's TLS certificate.
   - `pg_sats.ln_poll_interval` — seconds between invoice polls (default `5`).
   - `pg_sats.ln_implementation` — `lnd` or `cln` (default `lnd`).

4. **New table: `pg_sats.invoices`**

   ```sql
   CREATE TABLE pg_sats.invoices (
       payment_hash  text PRIMARY KEY,
       role_name     text NOT NULL,
       amount_sats   bigint NOT NULL,
       bolt11        text NOT NULL,
       status        text DEFAULT 'pending',  -- pending | settled | expired
       created_at    timestamptz DEFAULT now(),
       settled_at    timestamptz
   );
   ```

### Implementation status

| Phase | Status | Details |
|---|---|---|
| **1** | Completed | Core hooks, balances, SPI accounting. |
| **2a** | Completed | Real LND REST calls via libcurl (`generate_invoice`, bg-worker polling). |
| **2b** | Completed | `pg_sats.invoices` table + `generate_invoice()`. |
| **2c** | Completed | Background worker polls LND `/v2/invoices/lookup`; settles on payment. |
| **2d** | Pending | CLN support. |
| **2e** | Pending | HODL invoices. |


### Why a background worker instead of synchronous calls

A synchronous gRPC call inside a hook would block the query for the
duration of the network round-trip (and possibly a Lightning payment
settlement).  Background workers decouple invoice management from the
hot path, keeping query latency unaffected.
