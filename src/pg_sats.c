/*
 * pg_sats - Meter SQL queries in satoshis
 *
 * v2: Real Lightning Network invoice enforcement.
 *   - generate_invoice() calls LND REST API via libcurl
 *   - Background worker polls LND for settlement (no auto-mock)
 *   - enforce=true hard-blocks queries when balance is depleted,
 *     returning the pending BOLT-11 invoice so any payer can settle it
 */

#include "postgres.h"
#include "fmgr.h"
#include "executor/executor.h"
#include "utils/guc.h"
#include "utils/builtins.h"
#include "utils/snapmgr.h"
#include "access/xact.h"
#include "catalog/pg_type.h"
#include "executor/spi.h"
#include "miscadmin.h"
#include "tcop/utility.h"
#include "funcapi.h"
#include "utils/timestamp.h"
#include "postmaster/bgworker.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "storage/lwlock.h"
#include "storage/proc.h"
#include "storage/shmem.h"

#include <curl/curl.h>
#include <stdio.h>
#include <string.h>

PG_MODULE_MAGIC;

/* Return sentinels from deduct_sats() */
#define PG_SATS_NO_ACCOUNT   ((int64) -1)  /* role has no balance row        */
#define PG_SATS_INSUFFICIENT ((int64) -2)  /* enforce mode: balance too low  */

/* GUC variables */
static int   pg_sats_cost_per_query   = 1;
static bool  pg_sats_enforce          = false;
static char *pg_sats_ln_node_address  = NULL;
static char *pg_sats_ln_macaroon_path = NULL;
static char *pg_sats_ln_tls_cert_path = NULL;
static int   pg_sats_ln_poll_interval = 5;

/* Saved hook values */
static ExecutorStart_hook_type  prev_ExecutorStart  = NULL;
static ProcessUtility_hook_type prev_ProcessUtility = NULL;

/* Re-entrancy guard – prevents deduct_sats SPI queries from re-entering */
static bool pg_sats_in_hook = false;

/* Background worker exit flag */
static bool pg_sats_worker_should_exit = false;

/* Forward declarations */
void _PG_init(void);
void _PG_fini(void);
PGDLLEXPORT void pg_sats_worker_main(Datum main_arg);

/* ─── libcurl helpers ─── */

/*
 * Struct holding a growing response buffer for curl_write_cb.
 * Uses palloc/repalloc so memory is tied to the current MemoryContext.
 */
typedef struct
{
	char  *data;
	size_t len;
	size_t cap;
} CurlBuf;

static size_t
curl_write_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
	CurlBuf *buf   = (CurlBuf *) userdata;
	size_t   total = size * nmemb;

	if (buf->len + total + 1 > buf->cap)
	{
		size_t new_cap = buf->cap + total + 4096;
		buf->data = repalloc(buf->data, new_cap);
		buf->cap  = new_cap;
	}
	memcpy(buf->data + buf->len, ptr, total);
	buf->len        += total;
	buf->data[buf->len] = '\0';
	return total;
}

/* One-time curl init flag – safe because PG backends are single-threaded */
static bool curl_initialized = false;

static void
ensure_curl_initialized(void)
{
	if (!curl_initialized)
	{
		curl_global_init(CURL_GLOBAL_ALL);
		curl_initialized = true;
	}
}

/*
 * Read a binary file and return a lower-case hex string (palloc'd).
 * Returns NULL on any error.
 */
static char *
read_file_hex(const char *path)
{
	FILE    *f;
	long     fsize;
	uint8_t *raw;
	char    *hex;
	size_t   i;

	f = fopen(path, "rb");
	if (!f)
		return NULL;

	fseek(f, 0, SEEK_END);
	fsize = ftell(f);
	rewind(f);

	if (fsize <= 0)
	{
		fclose(f);
		return NULL;
	}

	raw = palloc((size_t) fsize);
	if (fread(raw, 1, (size_t) fsize, f) != (size_t) fsize)
	{
		fclose(f);
		pfree(raw);
		return NULL;
	}
	fclose(f);

	hex = palloc((size_t) fsize * 2 + 1);
	for (i = 0; i < (size_t) fsize; i++)
		snprintf(hex + i * 2, 3, "%02x", raw[i]);
	hex[fsize * 2] = '\0';

	pfree(raw);
	return hex;
}

/*
 * Decode a character in standard or URL-safe base64 to its 6-bit value.
 * Returns -1 for padding ('=') and invalid characters.
 */
static int
b64_char_val(char c)
{
	if (c >= 'A' && c <= 'Z') return c - 'A';
	if (c >= 'a' && c <= 'z') return c - 'a' + 26;
	if (c >= '0' && c <= '9') return c - '0' + 52;
	if (c == '+' || c == '-') return 62;  /* standard and URL-safe */
	if (c == '/' || c == '_') return 63;  /* standard and URL-safe */
	return -1;                             /* includes '=' (padding) */
}

/*
 * Decode a base64 or base64url string into raw bytes.
 * out must have at least ceil(in_len * 3/4) bytes.
 * Returns the number of bytes written, or -1 on error.
 */
static int
b64_decode(const char *in, size_t in_len, uint8_t *out)
{
	size_t   i       = 0;
	size_t   out_len = 0;
	uint32_t v;
	int      j, val, bits;

	while (i < in_len)
	{
		v    = 0;
		bits = 0;

		for (j = 0; j < 4 && i < in_len; j++, i++)
		{
			if (in[i] == '=')
			{
				v <<= 6;          /* padding: shift without adding bits */
			}
			else
			{
				val = b64_char_val(in[i]);
				if (val < 0)
					return -1;
				v     = (v << 6) | (uint32_t) val;
				bits += 6;
			}
		}

		if (bits >= 8)  out[out_len++] = (uint8_t)((v >> (bits - 8))  & 0xFF);
		if (bits >= 16) out[out_len++] = (uint8_t)((v >> (bits - 16)) & 0xFF);
		if (bits >= 24) out[out_len++] = (uint8_t)((v >> (bits - 24)) & 0xFF);
	}

	return (int) out_len;
}

/*
 * Extract a JSON string field value from a flat JSON object.
 * e.g. extract_json_string(buf, "payment_request") → palloc'd string or NULL.
 * Minimal implementation: does not handle escaped quotes or nested objects.
 */
static char *
extract_json_string(const char *json, const char *field)
{
	char        needle[128];
	const char *p, *start, *end;

	snprintf(needle, sizeof(needle), "\"%s\"", field);
	p = strstr(json, needle);
	if (!p)
		return NULL;
	p += strlen(needle);

	while (*p == ' ' || *p == '\t' || *p == ':') p++;
	if (*p != '"')
		return NULL;

	start = p + 1;
	end   = strchr(start, '"');
	if (!end)
		return NULL;

	return pnstrdup(start, end - start);
}

/*
 * Return true if the LND invoice JSON indicates a settled payment.
 * Handles both LND v2 ("state":"SETTLED") and older ("settled":true).
 */
static bool
lnd_invoice_is_settled(const char *json)
{
	char *state = extract_json_string(json, "state");

	if (state)
	{
		bool settled = (strcmp(state, "SETTLED") == 0);
		pfree(state);
		if (settled)
			return true;
	}

	/* Fallback for older LND versions */
	return (strstr(json, "\"settled\":true")    != NULL ||
	        strstr(json, "\"settled\": true")   != NULL);
}

/*
 * Make an HTTPS REST call to the configured LND node.
 *
 * method  – "GET" or "POST"
 * path    – e.g. "/v1/invoices" or "/v2/invoices/lookup?payment_hash=..."
 * body    – JSON request body (NULL for GET)
 *
 * Returns a palloc'd response string on HTTP 2xx, NULL otherwise.
 * Emits a WARNING on network or HTTP errors.
 */
static char *
lnd_rest_call(const char *method, const char *path, const char *body)
{
	CURL               *curl;
	CURLcode            res;
	CurlBuf             buf;
	char                url[512];
	char                mac_header[8192];  /* macaroons can be ~1 KB hex */
	char               *macaroon_hex = NULL;
	struct curl_slist  *headers      = NULL;
	char               *result       = NULL;
	long                http_code    = 0;

	if (!pg_sats_ln_node_address || !pg_sats_ln_macaroon_path)
	{
		ereport(WARNING,
				(errmsg("[pg_sats] Lightning node not configured — "
						"set pg_sats.ln_node_address and "
						"pg_sats.ln_macaroon_path")));
		return NULL;
	}

	ensure_curl_initialized();

	macaroon_hex = read_file_hex(pg_sats_ln_macaroon_path);
	if (!macaroon_hex)
	{
		ereport(WARNING,
				(errmsg("[pg_sats] could not read macaroon file: %s",
						pg_sats_ln_macaroon_path)));
		return NULL;
	}

	snprintf(url, sizeof(url), "https://%s%s", pg_sats_ln_node_address, path);

	buf.data    = palloc(4096);
	buf.len     = 0;
	buf.cap     = 4096;
	buf.data[0] = '\0';

	curl = curl_easy_init();
	if (!curl)
	{
		pfree(macaroon_hex);
		pfree(buf.data);
		return NULL;
	}

	snprintf(mac_header, sizeof(mac_header),
	         "Grpc-Metadata-macaroon: %s", macaroon_hex);
	pfree(macaroon_hex);

	headers = curl_slist_append(headers, mac_header);
	headers = curl_slist_append(headers, "Content-Type: application/json");

	curl_easy_setopt(curl, CURLOPT_URL,           url);
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER,    headers);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA,     &buf);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT,       10L);

	/* TLS: use provided cert, or skip peer verification for dev/local nodes */
	if (pg_sats_ln_tls_cert_path && pg_sats_ln_tls_cert_path[0])
		curl_easy_setopt(curl, CURLOPT_CAINFO,          pg_sats_ln_tls_cert_path);
	else
		curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER,  0L);

	if (strcmp(method, "POST") == 0)
	{
		curl_easy_setopt(curl, CURLOPT_POST,       1L);
		curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body ? body : "{}");
	}

	res = curl_easy_perform(curl);

	if (res == CURLE_OK)
	{
		curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
		if (http_code >= 200 && http_code < 300)
			result = pstrdup(buf.data);
		else
			ereport(WARNING,
					(errmsg("[pg_sats] LND returned HTTP %ld: %.256s",
							http_code, buf.data)));
	}
	else
	{
		ereport(WARNING,
				(errmsg("[pg_sats] LND request failed: %s",
						curl_easy_strerror(res))));
	}

	curl_slist_free_all(headers);
	curl_easy_cleanup(curl);
	pfree(buf.data);

	return result;
}

/* ─── Pending-invoice struct used by the background worker ─── */

#define PG_SATS_HASH_LEN 128
#define PG_SATS_ROLE_LEN  64

typedef struct
{
	char  hash[PG_SATS_HASH_LEN];
	char  role[PG_SATS_ROLE_LEN];
	int64 amount;
} PendingInvoice;

/* ─── Background worker ─── */

static void
pg_sats_worker_sigterm(SIGNAL_ARGS)
{
	int save_errno = errno;

	pg_sats_worker_should_exit = true;
	if (MyLatch)
		SetLatch(MyLatch);
	errno = save_errno;
}

PGDLLEXPORT void
pg_sats_worker_main(Datum main_arg)
{
	pqsignal(SIGTERM, pg_sats_worker_sigterm);
	BackgroundWorkerUnblockSignals();

	ensure_curl_initialized();

	BackgroundWorkerInitializeConnection("postgres", NULL, 0);

	while (!pg_sats_worker_should_exit)
	{
		int             ret;
		PendingInvoice *pending  = NULL;
		int             n        = 0;
		MemoryContext   old_ctx;

		(void) WaitLatch(MyLatch,
		                 WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
		                 pg_sats_ln_poll_interval * 1000L,
		                 PG_WAIT_EXTENSION);
		ResetLatch(MyLatch);
		CHECK_FOR_INTERRUPTS();

		/*
		 * Step 1 – Collect all pending invoices inside a transaction.
		 * Allocate the result array in TopMemoryContext so it survives
		 * after CommitTransactionCommand() releases the transaction context.
		 */
		SetCurrentStatementStartTimestamp();
		StartTransactionCommand();

		if (SPI_connect() == SPI_OK_CONNECT)
		{
			PushActiveSnapshot(GetTransactionSnapshot());

			ret = SPI_execute(
				"SELECT payment_hash, role_name, amount_sats "
				"FROM pg_sats.invoices WHERE status = 'pending'",
				false, 0);

			if (ret == SPI_OK_SELECT && SPI_processed > 0)
			{
				uint64 i;

				old_ctx = MemoryContextSwitchTo(TopMemoryContext);
				n       = (int) SPI_processed;
				pending = palloc(n * sizeof(PendingInvoice));
				MemoryContextSwitchTo(old_ctx);

				for (i = 0; i < (uint64) n; i++)
				{
					bool  isnull;
					char *h = SPI_getvalue(SPI_tuptable->vals[i],
					                       SPI_tuptable->tupdesc, 1);
					char *r = SPI_getvalue(SPI_tuptable->vals[i],
					                       SPI_tuptable->tupdesc, 2);
					Datum a = SPI_getbinval(SPI_tuptable->vals[i],
					                        SPI_tuptable->tupdesc, 3, &isnull);

					snprintf(pending[i].hash, PG_SATS_HASH_LEN,
					         "%s", h ? h : "");
					snprintf(pending[i].role, PG_SATS_ROLE_LEN,
					         "%s", r ? r : "");
					pending[i].amount = isnull ? 0 : DatumGetInt64(a);
				}
			}

			SPI_finish();
			PopActiveSnapshot();
		}
		CommitTransactionCommand();

		if (!pending || n == 0)
			continue;

		/*
		 * Step 2 – For each pending invoice, ask LND whether it settled.
		 * This runs outside any transaction since lnd_rest_call does I/O.
		 */
		for (int i = 0; i < n; i++)
		{
			char  path[512];
			char *response;

			if (!pending[i].hash[0])
				continue;

			/*
			 * LND v0.11+ supports lookup by hex payment hash directly.
			 * Falls back gracefully with a 404 on older nodes.
			 */
			snprintf(path, sizeof(path),
			         "/v2/invoices/lookup?payment_hash=%s",
			         pending[i].hash);

			response = lnd_rest_call("GET", path, NULL);

			if (response && lnd_invoice_is_settled(response))
			{
				char *query;

				/* Step 3 – Settle in DB and credit the role's balance */
				SetCurrentStatementStartTimestamp();
				StartTransactionCommand();

				if (SPI_connect() == SPI_OK_CONNECT)
				{
					PushActiveSnapshot(GetTransactionSnapshot());

					query = psprintf(
						"UPDATE pg_sats.invoices "
						"SET status = 'settled', settled_at = now() "
						"WHERE payment_hash = '%s'",
						pending[i].hash);
					SPI_execute(query, false, 0);
					pfree(query);

					query = psprintf(
						"SELECT pg_sats.deposit('%s', %ld)",
						pending[i].role, (long) pending[i].amount);
					SPI_execute(query, false, 0);
					pfree(query);

					SPI_finish();
					PopActiveSnapshot();
				}
				CommitTransactionCommand();

				ereport(LOG,
						(errmsg("[pg_sats] invoice settled: hash=%s "
								"role=%s amount=%ld sats",
								pending[i].hash,
								pending[i].role,
								(long) pending[i].amount)));
			}

			if (response)
				pfree(response);
		}

		pfree(pending);
	}

	curl_global_cleanup();
}

/* ─── Balance deduction ─── */

/*
 * Deduct `cost` sats from `rolename`'s balance.
 *
 * In enforce mode (pg_sats_enforce = true):
 *   - Pre-checks balance; if insufficient returns PG_SATS_INSUFFICIENT
 *     without touching the balance row.  *out_bolt11 (if non-NULL) is set
 *     to the most recent pending BOLT-11 invoice for this role so the
 *     caller can surface it in the error message (external payer support).
 *   - If balance is sufficient, proceeds with the UPDATE normally.
 *
 * In soft mode (pg_sats_enforce = false):
 *   - Always deducts; balance may go negative.
 *
 * Returns:
 *   >= 0              new balance after deduction
 *   PG_SATS_NO_ACCOUNT   role has no balance row (query passes through)
 *   PG_SATS_INSUFFICIENT enforce mode: balance < cost (query blocked)
 */
static int64
deduct_sats(const char *rolename, int cost, char **out_bolt11)
{
	int64 balance = PG_SATS_NO_ACCOUNT;
	int   ret;
	bool  isnull;
	Datum val;
	char *query;

	if (pg_sats_in_hook)
		return 0;

	pg_sats_in_hook = true;

	if (out_bolt11)
		*out_bolt11 = NULL;

	if (SPI_connect() != SPI_OK_CONNECT)
	{
		pg_sats_in_hook = false;
		return PG_SATS_NO_ACCOUNT;
	}

	/*
	 * Enforce mode: read the current balance first.  Only proceed with the
	 * deduction if the balance will remain non-negative.
	 */
	if (pg_sats_enforce)
	{
		query = psprintf(
			"SELECT balance_sats FROM pg_sats.balances "
			"WHERE role_name = '%s'",
			rolename);
		ret = SPI_execute(query, true, 1);
		pfree(query);

		if (ret == SPI_OK_SELECT && SPI_processed > 0)
		{
			val = SPI_getbinval(SPI_tuptable->vals[0],
			                    SPI_tuptable->tupdesc, 1, &isnull);
			balance = isnull ? 0 : DatumGetInt64(val);
		}
		else
		{
			/* No account → pass through */
			SPI_finish();
			pg_sats_in_hook = false;
			return PG_SATS_NO_ACCOUNT;
		}

		if (balance < (int64) cost)
		{
			/*
			 * Balance would go negative.  Look up the most recent pending
			 * BOLT-11 invoice so the caller can include it in the error –
			 * anyone (external payer) can pay this invoice to unblock the role.
			 */
			if (out_bolt11)
			{
				query = psprintf(
					"SELECT bolt11 FROM pg_sats.invoices "
					"WHERE role_name = '%s' AND status = 'pending' "
					"ORDER BY created_at DESC LIMIT 1",
					rolename);
				ret = SPI_execute(query, true, 1);
				pfree(query);

				if (ret == SPI_OK_SELECT && SPI_processed > 0)
				{
					char *b11 = SPI_getvalue(SPI_tuptable->vals[0],
					                         SPI_tuptable->tupdesc, 1);
					if (b11)
						*out_bolt11 = pstrdup(b11);
				}
			}

			SPI_finish();
			pg_sats_in_hook = false;
			return PG_SATS_INSUFFICIENT;
		}
	}

	/* Deduct the cost */
	query = psprintf(
		"UPDATE pg_sats.balances "
		"SET balance_sats = balance_sats - %d "
		"WHERE role_name = '%s' "
		"RETURNING balance_sats",
		cost, rolename);
	ret = SPI_execute(query, false, 1);
	pfree(query);

	if (ret == SPI_OK_UPDATE_RETURNING && SPI_processed > 0)
	{
		val = SPI_getbinval(SPI_tuptable->vals[0],
		                    SPI_tuptable->tupdesc, 1, &isnull);
		if (!isnull)
			balance = DatumGetInt64(val);
	}
	else if (SPI_processed == 0)
	{
		balance = PG_SATS_NO_ACCOUNT;
	}

	/* Append audit row */
	if (balance != PG_SATS_NO_ACCOUNT)
	{
		query = psprintf(
			"INSERT INTO pg_sats.query_history "
			"(role_name, cost_sats, balance_after, query_text) "
			"VALUES ('%s', %d, %ld, '(query)')",
			rolename, cost, (long) balance);
		SPI_execute(query, false, 0);
		pfree(query);
	}

	SPI_finish();
	pg_sats_in_hook = false;

	return balance;
}

/* ─── Executor hooks ─── */

/*
 * Raise the appropriate error or warning based on the deduction result.
 * Called from both ExecutorStart and ProcessUtility hooks.
 */
static void
pg_sats_handle_balance(const char *rolename, int64 balance, char *bolt11)
{
	if (balance == PG_SATS_INSUFFICIENT)
	{
		/* Hard block: query is aborted before it runs */
		if (bolt11)
			ereport(ERROR,
					(errcode(ERRCODE_INSUFFICIENT_RESOURCES),
					 errmsg("[pg_sats] balance depleted for role \"%s\" — "
					        "pay the invoice to continue:\n%s",
					        rolename, bolt11)));
		else
			ereport(ERROR,
					(errcode(ERRCODE_INSUFFICIENT_RESOURCES),
					 errmsg("[pg_sats] balance depleted for role \"%s\" — "
					        "generate a Lightning invoice with: "
					        "SELECT pg_sats.generate_invoice('%s', N)",
					        rolename, rolename)));
	}

	/* Soft-mode warnings (enforce = false, balance went low or negative) */
	if (!pg_sats_enforce)
	{
		if (balance == 0)
			ereport(NOTICE,
					(errmsg("[pg_sats] balance depleted for role \"%s\" — "
					        "top up to continue", rolename)));
		else if (balance < 0 && balance != PG_SATS_NO_ACCOUNT)
			ereport(WARNING,
					(errmsg("[pg_sats] role \"%s\" is %ld sats in the red",
					        rolename, (long)(-balance))));
	}
}

static void
pg_sats_ExecutorStart(QueryDesc *queryDesc, int eflags)
{
	if (!pg_sats_in_hook && pg_sats_cost_per_query > 0)
	{
		const char *rolename = GetUserNameFromId(GetUserId(), false);
		char       *bolt11   = NULL;
		int64       balance;

		balance = deduct_sats(rolename, pg_sats_cost_per_query, &bolt11);
		pg_sats_handle_balance(rolename, balance, bolt11);
	}

	if (prev_ExecutorStart)
		prev_ExecutorStart(queryDesc, eflags);
	else
		standard_ExecutorStart(queryDesc, eflags);
}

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
		char       *bolt11   = NULL;
		int64       balance;

		balance = deduct_sats(rolename, pg_sats_cost_per_query, &bolt11);
		pg_sats_handle_balance(rolename, balance, bolt11);
	}

	if (prev_ProcessUtility)
		prev_ProcessUtility(pstmt, queryString, readOnlyTree, context,
		                    params, queryEnv, dest, qc);
	else
		standard_ProcessUtility(pstmt, queryString, readOnlyTree, context,
		                        params, queryEnv, dest, qc);
}

/* ─── Module init / fini ─── */

void
_PG_init(void)
{
	DefineCustomIntVariable("pg_sats.cost_per_query",
	                        "Number of satoshis charged per query",
	                        NULL,
	                        &pg_sats_cost_per_query,
	                        1, 0, 10000,
	                        PGC_USERSET, 0,
	                        NULL, NULL, NULL);

	DefineCustomBoolVariable("pg_sats.enforce",
	                         "Block queries when sat balance is depleted",
	                         NULL,
	                         &pg_sats_enforce,
	                         false,
	                         PGC_USERSET, 0,
	                         NULL, NULL, NULL);

	DefineCustomStringVariable("pg_sats.ln_node_address",
	                           "LND REST address (host:port)",
	                           NULL,
	                           &pg_sats_ln_node_address,
	                           "localhost:8080",
	                           PGC_SIGHUP, 0,
	                           NULL, NULL, NULL);

	DefineCustomStringVariable("pg_sats.ln_macaroon_path",
	                           "Path to LND invoice macaroon file",
	                           NULL,
	                           &pg_sats_ln_macaroon_path,
	                           NULL,
	                           PGC_SIGHUP, 0,
	                           NULL, NULL, NULL);

	DefineCustomStringVariable("pg_sats.ln_tls_cert_path",
	                           "Path to LND TLS certificate (PEM)",
	                           NULL,
	                           &pg_sats_ln_tls_cert_path,
	                           NULL,
	                           PGC_SIGHUP, 0,
	                           NULL, NULL, NULL);

	DefineCustomIntVariable("pg_sats.ln_poll_interval",
	                        "Seconds between LND invoice polls",
	                        NULL,
	                        &pg_sats_ln_poll_interval,
	                        5, 1, 3600,
	                        PGC_SIGHUP, 0,
	                        NULL, NULL, NULL);

	/* Install hooks */
	prev_ExecutorStart  = ExecutorStart_hook;
	ExecutorStart_hook  = pg_sats_ExecutorStart;

	prev_ProcessUtility = ProcessUtility_hook;
	ProcessUtility_hook = pg_sats_ProcessUtility;

	/* Register background worker for LND invoice polling */
	{
		BackgroundWorker worker;

		memset(&worker, 0, sizeof(worker));
		worker.bgw_flags        = BGWORKER_SHMEM_ACCESS |
		                          BGWORKER_BACKEND_DATABASE_CONNECTION;
		worker.bgw_start_time   = BgWorkerStart_RecoveryFinished;
		worker.bgw_restart_time = 5;
		snprintf(worker.bgw_name,          BGW_MAXLEN, "pg_sats lightning poller");
		snprintf(worker.bgw_type,          BGW_MAXLEN, "pg_sats");
		snprintf(worker.bgw_library_name,  BGW_MAXLEN, "pg_sats");
		snprintf(worker.bgw_function_name, BGW_MAXLEN, "pg_sats_worker_main");
		worker.bgw_main_arg = (Datum) 0;
		RegisterBackgroundWorker(&worker);
	}

	MarkGUCPrefixReserved("pg_sats");
}

void
_PG_fini(void)
{
	ExecutorStart_hook  = prev_ExecutorStart;
	ProcessUtility_hook = prev_ProcessUtility;
}

/* ─── SQL-callable functions ─── */

PG_FUNCTION_INFO_V1(pg_sats_deposit);
PG_FUNCTION_INFO_V1(pg_sats_balance);
PG_FUNCTION_INFO_V1(pg_sats_history);
PG_FUNCTION_INFO_V1(pg_sats_generate_invoice);

/*
 * pg_sats.deposit(role text, amount_sats bigint) → bigint
 * Credits an account (upsert). Returns the new balance.
 */
Datum
pg_sats_deposit(PG_FUNCTION_ARGS)
{
	text  *role_text = PG_GETARG_TEXT_PP(0);
	int64  amount    = PG_GETARG_INT64(1);
	char  *rolename  = text_to_cstring(role_text);
	int64  new_balance = 0;
	int    ret;
	char  *query;
	bool   isnull;

	if (amount <= 0)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("deposit amount must be positive")));

	if (SPI_connect() != SPI_OK_CONNECT)
		ereport(ERROR, (errmsg("SPI_connect failed")));

	query = psprintf(
		"INSERT INTO pg_sats.balances (role_name, balance_sats) "
		"VALUES ('%s', %ld) "
		"ON CONFLICT (role_name) DO UPDATE "
		"SET balance_sats = pg_sats.balances.balance_sats + %ld "
		"RETURNING balance_sats",
		rolename, (long) amount, (long) amount);

	ret = SPI_execute(query, false, 1);
	pfree(query);

	if (ret == SPI_OK_INSERT_RETURNING && SPI_processed > 0)
	{
		Datum val = SPI_getbinval(SPI_tuptable->vals[0],
		                          SPI_tuptable->tupdesc, 1, &isnull);
		if (!isnull)
			new_balance = DatumGetInt64(val);
	}

	/* Audit the deposit as a negative cost */
	query = psprintf(
		"INSERT INTO pg_sats.query_history "
		"(role_name, cost_sats, balance_after, query_text) "
		"VALUES ('%s', -%ld, %ld, 'DEPOSIT')",
		rolename, (long) amount, (long) new_balance);
	SPI_execute(query, false, 0);
	pfree(query);

	SPI_finish();
	pfree(rolename);

	PG_RETURN_INT64(new_balance);
}

/*
 * pg_sats.balance(role text) → bigint
 * Returns the current sat balance for a role, or 0 if no account.
 */
Datum
pg_sats_balance(PG_FUNCTION_ARGS)
{
	text  *role_text = PG_GETARG_TEXT_PP(0);
	char  *rolename  = text_to_cstring(role_text);
	int64  balance   = 0;
	int    ret;
	char  *query;
	bool   isnull;

	if (SPI_connect() != SPI_OK_CONNECT)
		ereport(ERROR, (errmsg("SPI_connect failed")));

	query = psprintf(
		"SELECT balance_sats FROM pg_sats.balances WHERE role_name = '%s'",
		rolename);
	ret = SPI_execute(query, true, 1);
	pfree(query);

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
 * pg_sats.history(role text) → SETOF record
 * Returns up to 100 recent audit rows for a role.
 */
Datum
pg_sats_history(PG_FUNCTION_ARGS)
{
	FuncCallContext *funcctx;
	int              call_cntr;
	int              max_calls;

	if (SRF_IS_FIRSTCALL())
	{
		MemoryContext  oldcontext;
		text          *role_text = PG_GETARG_TEXT_PP(0);
		char          *rolename  = text_to_cstring(role_text);
		char          *query;
		int            ret;
		TupleDesc      tupdesc;

		funcctx    = SRF_FIRSTCALL_INIT();
		oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

		if (SPI_connect() != SPI_OK_CONNECT)
			ereport(ERROR, (errmsg("SPI_connect failed")));

		query = psprintf(
			"SELECT ts, cost_sats, balance_after, query_text "
			"FROM pg_sats.query_history "
			"WHERE role_name = '%s' "
			"ORDER BY ts DESC LIMIT 100",
			rolename);
		ret = SPI_execute(query, true, 0);
		pfree(query);

		if (ret != SPI_OK_SELECT)
			ereport(ERROR, (errmsg("failed to query history")));

		funcctx->max_calls = SPI_processed;

		tupdesc = CreateTemplateTupleDesc(4);
		TupleDescInitEntry(tupdesc, 1, "ts",            TIMESTAMPTZOID, -1, 0);
		TupleDescInitEntry(tupdesc, 2, "cost_sats",     INT4OID,        -1, 0);
		TupleDescInitEntry(tupdesc, 3, "balance_after", INT8OID,        -1, 0);
		TupleDescInitEntry(tupdesc, 4, "query_text",    TEXTOID,        -1, 0);
		funcctx->tuple_desc = BlessTupleDesc(tupdesc);

		if (SPI_processed > 0)
			funcctx->user_fctx = SPI_tuptable;
		else
		{
			SPI_finish();
			funcctx->user_fctx = NULL;
		}

		MemoryContextSwitchTo(oldcontext);
		pfree(rolename);
	}

	funcctx   = SRF_PERCALL_SETUP();
	call_cntr = funcctx->call_cntr;
	max_calls = funcctx->max_calls;

	if (call_cntr < max_calls && funcctx->user_fctx != NULL)
	{
		SPITupleTable *tuptable = (SPITupleTable *) funcctx->user_fctx;
		HeapTuple      tuple;
		Datum          values[4];
		bool           nulls[4] = {false, false, false, false};
		bool           isnull;

		values[0] = SPI_getbinval(tuptable->vals[call_cntr],
		                           tuptable->tupdesc, 1, &isnull);
		nulls[0]  = isnull;
		values[1] = SPI_getbinval(tuptable->vals[call_cntr],
		                           tuptable->tupdesc, 2, &isnull);
		nulls[1]  = isnull;
		values[2] = SPI_getbinval(tuptable->vals[call_cntr],
		                           tuptable->tupdesc, 3, &isnull);
		nulls[2]  = isnull;
		values[3] = SPI_getbinval(tuptable->vals[call_cntr],
		                           tuptable->tupdesc, 4, &isnull);
		nulls[3]  = isnull;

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

/*
 * pg_sats.generate_invoice(role text, amount_sats bigint) → text
 *
 * Calls LND's POST /v1/invoices to create a real BOLT-11 invoice.
 * Stores the payment hash (hex) and bolt11 string in pg_sats.invoices.
 * Returns the bolt11 payment request string.
 *
 * External payer support: the returned BOLT-11 string can be paid by
 * anyone — once the background worker detects settlement via LND, the
 * role's balance is credited and future queries are unblocked.
 */
Datum
pg_sats_generate_invoice(PG_FUNCTION_ARGS)
{
	text    *role_text = PG_GETARG_TEXT_PP(0);
	int64    amount    = PG_GETARG_INT64(1);
	char    *rolename  = text_to_cstring(role_text);
	char     req_body[512];
	char    *response;
	char    *bolt11;
	char    *r_hash_b64;
	uint8_t  r_hash_bytes[64];
	char     r_hash_hex[129];   /* 32 bytes = 64 hex chars + NUL */
	int      decoded_len;
	int      i;
	char    *query;

	if (amount <= 0)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("invoice amount must be positive")));

	/* Build LND AddInvoice request */
	snprintf(req_body, sizeof(req_body),
	         "{\"value\": %ld, \"memo\": \"pg_sats:%s\"}",
	         (long) amount, rolename);

	response = lnd_rest_call("POST", "/v1/invoices", req_body);
	if (!response)
		ereport(ERROR,
				(errmsg("[pg_sats] failed to contact Lightning node — "
				        "check pg_sats.ln_node_address and "
				        "pg_sats.ln_macaroon_path")));

	bolt11     = extract_json_string(response, "payment_request");
	r_hash_b64 = extract_json_string(response, "r_hash");

	if (!bolt11 || !r_hash_b64)
	{
		pfree(response);
		ereport(ERROR,
				(errmsg("[pg_sats] unexpected LND response: %.256s",
				        response)));
	}

	/* Convert base64 r_hash → hex for storage and polling */
	decoded_len = b64_decode(r_hash_b64, strlen(r_hash_b64), r_hash_bytes);
	if (decoded_len <= 0 || decoded_len > 32)
	{
		pfree(response);
		ereport(ERROR,
				(errmsg("[pg_sats] could not decode r_hash from LND response")));
	}

	for (i = 0; i < decoded_len; i++)
		snprintf(r_hash_hex + i * 2, 3, "%02x", r_hash_bytes[i]);
	r_hash_hex[decoded_len * 2] = '\0';

	/* Persist invoice record */
	if (SPI_connect() != SPI_OK_CONNECT)
	{
		pfree(response);
		ereport(ERROR, (errmsg("SPI_connect failed")));
	}

	query = psprintf(
		"INSERT INTO pg_sats.invoices "
		"(payment_hash, role_name, amount_sats, bolt11) "
		"VALUES ('%s', '%s', %ld, %s) "
		"ON CONFLICT (payment_hash) DO NOTHING",
		r_hash_hex,
		rolename,
		(long) amount,
		quote_literal_cstr(bolt11));

	SPI_execute(query, false, 0);
	pfree(query);
	SPI_finish();

	pfree(response);
	pfree(rolename);

	PG_RETURN_TEXT_P(cstring_to_text(bolt11));
}
