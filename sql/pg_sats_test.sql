-- Manual test script for pg_sats
-- Run after: CREATE EXTENSION pg_sats;

-- 1. Deposit sats
SELECT pg_sats.deposit(current_user, 100);

-- 2. Check balance
SELECT pg_sats.balance(current_user);

-- 3. Run some queries (each costs 1 sat by default)
SELECT 1;
SELECT 2;
SELECT 3;

-- 4. Check balance again (should be ~95, accounting for the queries above + internal queries)
SELECT pg_sats.balance(current_user);

-- 5. Enable enforcement
SET pg_sats.enforce = true;
SET pg_sats.cost_per_query = 10;

-- 6. Check history
SELECT * FROM pg_sats.history(current_user);
