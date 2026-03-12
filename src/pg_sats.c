/*
 * pg_sats - Meter SQL queries in satoshis
 *
 * Every query costs sats. No balance = no query (or graceful degradation).
 * Uses ExecutorStart_hook to intercept queries and deduct from per-role balances.
 */

#include "postgres.h"
#include "fmgr.h"
#include "executor/executor.h"
#include "utils/guc.h"
#include "utils/builtins.h"
#include "utils/snapmgr.h"
#include "access/xact.h"
#include "catalog/pg_type.h"
#include "commands/dbcommands.h"
#include "executor/spi.h"
#include "miscadmin.h"
#include "tcop/utility.h"
#include "funcapi.h"
#include "utils/timestamp.h"

PG_MODULE_MAGIC;

/* GUC variables */
static int pg_sats_cost_per_query = 1;
static bool pg_sats_enforce = false;

/* Saved hook values */
static ExecutorStart_hook_type prev_ExecutorStart = NULL;
static ProcessUtility_hook_type prev_ProcessUtility = NULL;

/* Forward declarations */
void _PG_init(void);
void _PG_fini(void);

static bool pg_sats_in_hook = false;

/*
 * Deduct sats from the current user's balance.
 * Returns the remaining balance, or -1 if the user has no account.
 */
static int64
deduct_sats(const char *rolename, int cost)
{
	int64 balance = -1;
	int ret;
	bool isnull;
	Datum val;
	char query[512];

	if (pg_sats_in_hook)
		return 0;

	pg_sats_in_hook = true;

	if (SPI_connect() != SPI_OK_CONNECT)
	{
		pg_sats_in_hook = false;
		return -1;
	}

	/* Try to deduct and return new balance in one UPDATE ... RETURNING */
	snprintf(query, sizeof(query),
			 "UPDATE pg_sats.balances "
			 "SET balance_sats = balance_sats - %d "
			 "WHERE role_name = '%s' "
			 "RETURNING balance_sats",
			 cost, rolename);

	ret = SPI_execute(query, false, 1);
	if (ret == SPI_OK_UPDATE_RETURNING && SPI_processed > 0)
	{
		val = SPI_getbinval(SPI_tuptable->vals[0],
							SPI_tuptable->tupdesc, 1, &isnull);
		if (!isnull)
			balance = DatumGetInt64(val);
	}
	else if (SPI_processed == 0)
	{
		/* No row for this role - balance stays -1 (no account) */
		balance = -1;
	}

	/* Log to history */
	if (balance != -1)
	{
		snprintf(query, sizeof(query),
				 "INSERT INTO pg_sats.query_history (role_name, cost_sats, balance_after, query_text) "
				 "VALUES ('%s', %d, %ld, '(query)')",
				 rolename, cost, (long)balance);
		SPI_execute(query, false, 0);
	}

	SPI_finish();
	pg_sats_in_hook = false;

	return balance;
}

/*
 * ExecutorStart hook - intercepts DML queries (SELECT, INSERT, UPDATE, DELETE)
 */
static void
pg_sats_ExecutorStart(QueryDesc *queryDesc, int eflags)
{
	if (!pg_sats_in_hook && pg_sats_cost_per_query > 0)
	{
		const char *rolename = GetUserNameFromId(GetUserId(), false);
		int64 balance;

		balance = deduct_sats(rolename, pg_sats_cost_per_query);

		if (pg_sats_enforce)
		{
			if (balance == 0)
			{
				ereport(NOTICE,
						(errmsg("[pg_sats] balance depleted for role \"%s\" — "
								"top up to continue", rolename)));
			}
			else if (balance < 0 && balance != -1)
			{
				ereport(WARNING,
						(errmsg("[pg_sats] role \"%s\" is %ld sats in the red",
								rolename, (long)(-balance))));
			}
		}
	}

	/* Call the previous hook or the standard function */
	if (prev_ExecutorStart)
		prev_ExecutorStart(queryDesc, eflags);
	else
		standard_ExecutorStart(queryDesc, eflags);
}

/*
 * ProcessUtility hook - intercepts utility statements (CREATE, DROP, etc.)
 */
static void
pg_sats_ProcessUtility(PlannedStmt *pstmt,
					   const char *queryString,
					   bool readOnlyTree,
					   ProcessUtilityContext context,
					   ParamListInfo params,
					   QueryEnvironment *queryEnv,
					   DestReceiver *dest,
					   QueryCompletion *qc)
{
	if (!pg_sats_in_hook && pg_sats_cost_per_query > 0)
	{
		const char *rolename = GetUserNameFromId(GetUserId(), false);
		int64 balance;

		balance = deduct_sats(rolename, pg_sats_cost_per_query);

		if (pg_sats_enforce)
		{
			if (balance == 0)
			{
				ereport(NOTICE,
						(errmsg("[pg_sats] balance depleted for role \"%s\" — "
								"top up to continue", rolename)));
			}
			else if (balance < 0 && balance != -1)
			{
				ereport(WARNING,
						(errmsg("[pg_sats] role \"%s\" is %ld sats in the red",
								rolename, (long)(-balance))));
			}
		}
	}

	/* Call the previous hook or the standard function */
	if (prev_ProcessUtility)
		prev_ProcessUtility(pstmt, queryString, readOnlyTree, context,
							params, queryEnv, dest, qc);
	else
		standard_ProcessUtility(pstmt, queryString, readOnlyTree, context,
								params, queryEnv, dest, qc);
}

/*
 * Module initialization
 */
void
_PG_init(void)
{
	/* Define GUC: pg_sats.cost_per_query */
	DefineCustomIntVariable("pg_sats.cost_per_query",
							"Number of satoshis charged per query",
							NULL,
							&pg_sats_cost_per_query,
							1,     /* default */
							0,     /* min */
							10000, /* max */
							PGC_USERSET,
							0,
							NULL, NULL, NULL);

	/* Define GUC: pg_sats.enforce */
	DefineCustomBoolVariable("pg_sats.enforce",
							 "Whether to enforce sat balance checks",
							 NULL,
							 &pg_sats_enforce,
							 false, /* default */
							 PGC_USERSET,
							 0,
							 NULL, NULL, NULL);

	/* Install hooks */
	prev_ExecutorStart = ExecutorStart_hook;
	ExecutorStart_hook = pg_sats_ExecutorStart;

	prev_ProcessUtility = ProcessUtility_hook;
	ProcessUtility_hook = pg_sats_ProcessUtility;

	MarkGUCPrefixReserved("pg_sats");
}

/*
 * Module teardown
 */
void
_PG_fini(void)
{
	ExecutorStart_hook = prev_ExecutorStart;
	ProcessUtility_hook = prev_ProcessUtility;
}

/* ─── SQL-callable functions ─── */

PG_FUNCTION_INFO_V1(pg_sats_deposit);
PG_FUNCTION_INFO_V1(pg_sats_balance);
PG_FUNCTION_INFO_V1(pg_sats_history);

/*
 * pg_sats.deposit(role text, amount_sats bigint) -> bigint
 * Credits an account. Creates the row if it doesn't exist.
 * Returns the new balance.
 */
Datum
pg_sats_deposit(PG_FUNCTION_ARGS)
{
	text *role_text = PG_GETARG_TEXT_PP(0);
	int64 amount = PG_GETARG_INT64(1);
	char *rolename = text_to_cstring(role_text);
	int64 new_balance = 0;
	int ret;
	char query[512];
	bool isnull;

	if (amount <= 0)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("deposit amount must be positive")));

	if (SPI_connect() != SPI_OK_CONNECT)
		ereport(ERROR, (errmsg("SPI_connect failed")));

	snprintf(query, sizeof(query),
			 "INSERT INTO pg_sats.balances (role_name, balance_sats) "
			 "VALUES ('%s', %ld) "
			 "ON CONFLICT (role_name) DO UPDATE "
			 "SET balance_sats = pg_sats.balances.balance_sats + %ld "
			 "RETURNING balance_sats",
			 rolename, (long)amount, (long)amount);

	ret = SPI_execute(query, false, 1);
	if (ret == SPI_OK_INSERT_RETURNING && SPI_processed > 0)
	{
		Datum val = SPI_getbinval(SPI_tuptable->vals[0],
								 SPI_tuptable->tupdesc, 1, &isnull);
		if (!isnull)
			new_balance = DatumGetInt64(val);
	}

	/* Log the deposit */
	snprintf(query, sizeof(query),
			 "INSERT INTO pg_sats.query_history (role_name, cost_sats, balance_after, query_text) "
			 "VALUES ('%s', -%ld, %ld, 'DEPOSIT')",
			 rolename, (long)amount, (long)new_balance);
	SPI_execute(query, false, 0);

	SPI_finish();
	pfree(rolename);

	PG_RETURN_INT64(new_balance);
}

/*
 * pg_sats.balance(role text) -> bigint
 * Returns the current balance for a role, or 0 if no account exists.
 */
Datum
pg_sats_balance(PG_FUNCTION_ARGS)
{
	text *role_text = PG_GETARG_TEXT_PP(0);
	char *rolename = text_to_cstring(role_text);
	int64 balance = 0;
	int ret;
	char query[256];
	bool isnull;

	if (SPI_connect() != SPI_OK_CONNECT)
		ereport(ERROR, (errmsg("SPI_connect failed")));

	snprintf(query, sizeof(query),
			 "SELECT balance_sats FROM pg_sats.balances WHERE role_name = '%s'",
			 rolename);

	ret = SPI_execute(query, true, 1);
	if (ret == SPI_OK_SELECT && SPI_processed > 0)
	{
		Datum val = SPI_getbinval(SPI_tuptable->vals[0],
								 SPI_tuptable->tupdesc, 1, &isnull);
		if (!isnull)
			balance = DatumGetInt64(val);
	}

	SPI_finish();
	pfree(rolename);

	PG_RETURN_INT64(balance);
}

/*
 * pg_sats.history(role text) -> SETOF record
 * Returns the query history for a role.
 */
Datum
pg_sats_history(PG_FUNCTION_ARGS)
{
	FuncCallContext *funcctx;
	int call_cntr;
	int max_calls;

	if (SRF_IS_FIRSTCALL())
	{
		MemoryContext oldcontext;
		text *role_text = PG_GETARG_TEXT_PP(0);
		char *rolename = text_to_cstring(role_text);
		char query[512];
		int ret;
		TupleDesc tupdesc;

		funcctx = SRF_FIRSTCALL_INIT();
		oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

		if (SPI_connect() != SPI_OK_CONNECT)
			ereport(ERROR, (errmsg("SPI_connect failed")));

		snprintf(query, sizeof(query),
				 "SELECT ts, cost_sats, balance_after, query_text "
				 "FROM pg_sats.query_history "
				 "WHERE role_name = '%s' "
				 "ORDER BY ts DESC "
				 "LIMIT 100",
				 rolename);

		ret = SPI_execute(query, true, 0);
		if (ret != SPI_OK_SELECT)
			ereport(ERROR, (errmsg("failed to query history")));

		funcctx->max_calls = SPI_processed;

		/* Build a tupdesc for our output */
		tupdesc = CreateTemplateTupleDesc(4);
		TupleDescInitEntry(tupdesc, 1, "ts", TIMESTAMPTZOID, -1, 0);
		TupleDescInitEntry(tupdesc, 2, "cost_sats", INT4OID, -1, 0);
		TupleDescInitEntry(tupdesc, 3, "balance_after", INT8OID, -1, 0);
		TupleDescInitEntry(tupdesc, 4, "query_text", TEXTOID, -1, 0);

		funcctx->tuple_desc = BlessTupleDesc(tupdesc);

		/* Copy SPI results into our memory context */
		if (SPI_processed > 0)
		{
			funcctx->user_fctx = SPI_tuptable;
			/* Keep SPI connection open until we're done */
		}
		else
		{
			SPI_finish();
			funcctx->user_fctx = NULL;
		}

		MemoryContextSwitchTo(oldcontext);
		pfree(rolename);
	}

	funcctx = SRF_PERCALL_SETUP();
	call_cntr = funcctx->call_cntr;
	max_calls = funcctx->max_calls;

	if (call_cntr < max_calls && funcctx->user_fctx != NULL)
	{
		SPITupleTable *tuptable = (SPITupleTable *)funcctx->user_fctx;
		HeapTuple tuple;
		Datum values[4];
		bool nulls[4] = {false, false, false, false};
		bool isnull;

		/* Extract values from SPI result */
		values[0] = SPI_getbinval(tuptable->vals[call_cntr],
								  tuptable->tupdesc, 1, &isnull);
		nulls[0] = isnull;
		values[1] = SPI_getbinval(tuptable->vals[call_cntr],
								  tuptable->tupdesc, 2, &isnull);
		nulls[1] = isnull;
		values[2] = SPI_getbinval(tuptable->vals[call_cntr],
								  tuptable->tupdesc, 3, &isnull);
		nulls[2] = isnull;
		values[3] = SPI_getbinval(tuptable->vals[call_cntr],
								  tuptable->tupdesc, 4, &isnull);
		nulls[3] = isnull;

		tuple = heap_form_tuple(funcctx->tuple_desc, values, nulls);

		if (call_cntr == max_calls - 1)
			SPI_finish();

		SRF_RETURN_NEXT(funcctx, HeapTupleGetDatum(tuple));
	}
	else
	{
		if (funcctx->user_fctx != NULL && call_cntr == 0)
			SPI_finish();
		SRF_RETURN_DONE(funcctx);
	}
}
