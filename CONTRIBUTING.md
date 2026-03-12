# Contributing to pg_sats

Thanks for your interest in contributing to pg_sats!  This guide covers
everything you need to build, test, and submit changes.

---

## Build Environment Setup

### Prerequisites

| Requirement | Why |
|---|---|
| **PostgreSQL 14+** (server + dev headers) | Extension API and PGXS build system |
| **pg_config** on `$PATH` | Locates include dirs, lib dirs, and PGXS makefile |
| **C compiler** (gcc or clang) | Compiles the shared library |
| **make** (GNU Make) | Drives the PGXS build |

### Installing prerequisites

**Debian / Ubuntu:**

```bash
sudo apt install postgresql-server-dev-16 build-essential
```

**Fedora / RHEL:**

```bash
sudo dnf install postgresql-server-devel gcc make
```

**macOS (Homebrew):**

```bash
brew install postgresql@16
export PATH="/opt/homebrew/opt/postgresql@16/bin:$PATH"
```

**Arch Linux:**

```bash
sudo pacman -S postgresql-libs
```

### Verify pg_config

```bash
pg_config --version
# Should print: PostgreSQL 14.x / 15.x / 16.x / 17.x
```

If you have multiple PostgreSQL versions installed, point the build at
the right one:

```bash
make PG_CONFIG=/usr/lib/postgresql/16/bin/pg_config
```

---

## Compile and Install

```bash
# Clone
git clone https://github.com/jmassie/pg-sats-per-query.git
cd pg-sats-per-query

# Build
make

# Install (may need sudo for system-wide pg directories)
sudo make install
```

### Enable the extension

1. Add to `postgresql.conf`:

   ```
   shared_preload_libraries = 'pg_sats'
   ```

2. Restart PostgreSQL:

   ```bash
   sudo systemctl restart postgresql
   ```

3. Create the extension in your database:

   ```sql
   CREATE EXTENSION pg_sats;
   ```

---

## Running the Test Script

The test script lives at `sql/pg_sats_test.sql`.  It exercises deposits,
balance checks, query metering, enforcement, and history.

```bash
psql -f sql/pg_sats_test.sql
```

What the test does:

1. Deposits 100 sats to the current role.
2. Checks that the balance is 100.
3. Runs three SELECT queries (each costs 1 sat by default).
4. Checks the balance again (expect ~95, since internal SPI queries also
   get metered before the re-entrancy guard kicks in on nested calls).
5. Enables enforcement and raises the cost to 10 sats.
6. Displays spending history.

Review the output for any `ERROR` lines.  NOTICE and WARNING messages
from enforcement are expected.

### Running against a non-default database

```bash
psql -d mydb -f sql/pg_sats_test.sql
```

---

## How to Add New GUCs

GUCs (Grand Unified Configuration) are PostgreSQL's runtime parameters.
pg_sats currently defines two: `pg_sats.cost_per_query` and
`pg_sats.enforce`.

To add a new one:

### 1. Declare the backing variable

```c
/* top of pg_sats.c, near the other GUC variables */
static int pg_sats_my_new_setting = 42;  /* default value */
```

### 2. Register it in `_PG_init()`

```c
DefineCustomIntVariable(
    "pg_sats.my_new_setting",        /* name */
    "Short description.",            /* short_desc */
    NULL,                            /* long_desc */
    &pg_sats_my_new_setting,         /* valueAddr */
    42,                              /* bootValue */
    0,                               /* minValue */
    1000,                            /* maxValue */
    PGC_USERSET,                     /* context */
    0,                               /* flags */
    NULL, NULL, NULL);               /* hooks */
```

**Context levels** (pick the most restrictive that works):

| Context | Who can change it | When |
|---|---|---|
| `PGC_USERSET` | Any user via `SET` | Anytime |
| `PGC_SUSET` | Superuser only via `SET` | Anytime |
| `PGC_SIGHUP` | `postgresql.conf` + reload | SIGHUP |
| `PGC_POSTMASTER` | `postgresql.conf` only | Server restart |

For security-sensitive settings (like the v2 Lightning node address),
use `PGC_SIGHUP` or `PGC_POSTMASTER`.

### 3. Use the variable

Reference `pg_sats_my_new_setting` directly in your hook or function
code.  PostgreSQL keeps it in sync with the configured value.

### 4. Document it

Add the new GUC to the Configuration table in `README.md`.

---

## v2 Lightning Roadmap — How You Can Help

The next major milestone is real Lightning Network integration.  See
`ARCHITECTURE.md` for the full design.  Here's where contributors can
make the biggest impact:

### Good first issues

- **Parameterized SPI queries** — Replace `snprintf`-based query
  building in `deduct_sats()` with `SPI_execute_with_args` for safer
  query construction.
- **Configurable history limit** — Add a `pg_sats.max_history_rows` GUC
  instead of the hard-coded `LIMIT 100`.
- **Per-table cost overrides** — Add a `pg_sats.table_costs`
  configuration table and walk the range table in ExecutorStart to look
  up per-relation costs.

### Medium complexity

- **`pg_sats.invoices` table + migration** — Write the
  `pg_sats--0.1.0--0.2.0.sql` upgrade script that adds the invoices
  table.
- **LND REST client** — Implement `generate_invoice()` using LND's REST
  API (simpler than gRPC; no protobuf dependency).
- **Invoice status function** — `pg_sats.invoice_status(payment_hash)`
  that queries the Lightning node.

### Advanced

- **Background worker** — Implement the `pg_sats_ln` background worker
  that polls for settled invoices and auto-deposits.
- **CLN support** — Add Core Lightning's commando or gRPC interface as
  an alternative backend.
- **HODL invoice escrow** — Pre-pay model where the invoice is held
  until the query completes successfully.

If you're interested in tackling any of these, open an issue first so we
can discuss the approach.

---

## PR Guidelines

### Before submitting

- [ ] Code compiles cleanly with `make` (no warnings with `-Wall`).
- [ ] The test script (`sql/pg_sats_test.sql`) passes without errors.
- [ ] New GUCs are documented in `README.md`.
- [ ] New SQL objects have upgrade scripts (e.g.,
      `pg_sats--0.1.0--0.2.0.sql`).

### Code style

- **Indentation:** Tabs for indentation (matching PostgreSQL convention).
- **Braces:** Opening brace on the same line as the control statement.
- **Naming:** `pg_sats_` prefix for all global symbols. Static
  functions and variables use the same prefix for consistency.
- **Comments:** Use `/* … */` style.  Keep comments concise; prefer
  self-documenting code.
- **Line length:** Soft limit of 80 characters.  Don't contort code to
  fit; readability wins.

### Commit messages

- Use the format: `type: short description`
- Types: `feat`, `fix`, `docs`, `refactor`, `test`, `chore`
- Examples:
  - `feat: add per-table cost overrides`
  - `fix: reset re-entrancy guard on SPI_connect failure`
  - `docs: document new GUC parameters`

### Review process

1. Open a PR against `main`.
2. Describe what changed and why.
3. One approval required before merge.
4. Squash-merge preferred for single-concern PRs.

---

## License

By contributing to pg_sats, you agree that your contributions will be
licensed under the MIT License.
