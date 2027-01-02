/*-------------------------------------------------------------------------
 *
 * clusterquery.c
 *    Run one statement in a separate session in this cluster.
 *
 * Keep even the analysis of the target statement in its own database.
 * Publish the entire request before launch, then drain a single queue of
 * protocol messages.  Neither backend needs to send while receiving.
 * There is no shared snapshot or transaction state.
 *
 * Copyright (c) 2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *    src/backend/tcop/clusterquery.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/heaptoast.h"
#include "access/htup_details.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "catalog/pg_database.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "commands/defrem.h"
#include "funcapi.h"
#include "libpq/libpq.h"
#include "libpq/pqformat.h"
#include "libpq/pqmq.h"
#include "libpq/protocol.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "parser/analyze.h"
#include "pgstat.h"
#include "postmaster/bgworker.h"
#include "storage/ipc.h"
#include "storage/proc.h"
#include "tcop/clusterquery.h"
#include "tcop/pquery.h"
#include "tcop/tcopprot.h"
#include "tcop/utility.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rls.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/timeout.h"
#include "utils/tuplestore.h"

/* Private messages on the redirected protocol stream. */
#define CLUSTER_TUPLE 'r'
#define CLUSTER_DESC 'd'

#define CLUSTER_QUEUE_SIZE (64 * 1024)

/* Followed by a query string and a MAXALIGN'd result queue. */
typedef struct ClusterRequest
{
	Oid			database;
	Oid			role;
	Oid			function;
	bool		self;
	bool		row_security;
	int			lock_timeout;
	int			statement_timeout;
	Size		queue_offset;
} ClusterRequest;

typedef struct ClusterWorker
{
	BackgroundWorkerHandle *handle;
	shm_mq_handle *queue;
} ClusterWorker;

typedef struct ClusterResult
{
	TupleDesc	desc;
	Tuplestorestate *store;
	bool		described;
	char	   *tag;
} ClusterResult;

/*
 * A worker does not perform client authentication.  Require permission
 * in each database, even without a second login.  Never turn
 * a temporary change of identity into a fresh login.
 */
static void
check_cluster_access(Oid function)
{
	AclResult	aclresult;

	if (InSecurityRestrictedOperation())
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("cannot make a cluster call within a security-restricted operation")));
	if (InLocalUserIdChange() ||
		GetUserId() != GetAuthenticatedUserId() ||
		GetUserId() != GetSessionUserId())
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("cluster calls require the authenticated role")));

	aclresult = object_aclcheck(ProcedureRelationId, function,
								GetUserId(), ACL_EXECUTE);
	if (aclresult != ACLCHECK_OK)
		aclcheck_error(aclresult, OBJECT_FUNCTION, get_func_name(function));
}

/* Never resolve an arbitrary target type OID in the caller's catalogs. */
static void
check_cluster_attribute(Form_pg_attribute attr)
{
	switch (attr->atttypid)
	{
		case BOOLOID:
		case BYTEAOID:
		case CHAROID:
		case NAMEOID:
		case INT8OID:
		case INT2OID:
		case INT4OID:
		case TEXTOID:
		case OIDOID:
		case OID8OID:
		case XIDOID:
		case XID8OID:
		case TIDOID:
		case CIDOID:
		case PG_LSNOID:
		case PG_NODE_TREEOID:
		case INT2VECTOROID:
		case OIDVECTOROID:
		case ACLITEMARRAYOID:
		case TEXTARRAYOID:
		case NAMEARRAYOID:
		case OIDARRAYOID:
		case BOOLARRAYOID:
		case INT2ARRAYOID:
		case INT4ARRAYOID:
		case INT8ARRAYOID:
		case VARCHARARRAYOID:
		case UUIDARRAYOID:
		case FLOAT4ARRAYOID:
		case FLOAT8ARRAYOID:
		case FLOAT4OID:
		case FLOAT8OID:
		case BPCHAROID:
		case VARCHAROID:
		case DATEOID:
		case TIMEOID:
		case TIMESTAMPOID:
		case TIMESTAMPTZOID:
		case INTERVALOID:
		case TIMETZOID:
		case NUMERICOID:
		case UUIDOID:
		case JSONOID:
		case JSONBOID:
			break;
		default:
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("type %s is not supported in cluster query results",
							format_type_be(attr->atttypid)),
					 errhint("Cast the column to a supported type in the target database.")));
	}
}

/* Check result types before transmitting even the first row. */
static void
send_cluster_description(TupleDesc desc)
{
	StringInfoData buf;

	pq_beginmessage(&buf, CLUSTER_DESC);
	pq_sendint16(&buf, desc->natts);
	for (int i = 0; i < desc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(desc, i);

		check_cluster_attribute(att);
		pq_sendint32(&buf, att->atttypid);
		pq_sendint32(&buf, att->atttypmod);
	}
	pq_endmessage(&buf);
}

/* Check the shape even if no rows follow. */
static void
receive_description(StringInfo msg, ClusterResult *result)
{
	int			ncols = pq_getmsgint(msg, 2);

	if (!result->desc || result->desc->natts != ncols)
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("cluster query result does not match the expected row type")));
	for (int i = 0; i < ncols; i++)
	{
		Oid			type = pq_getmsgint(msg, 4);
		int32		typmod = pq_getmsgint(msg, 4);
		Form_pg_attribute att = TupleDescAttr(result->desc, i);

		if (att->attisdropped || att->atttypid != type ||
			(att->atttypmod >= 0 && att->atttypmod != typmod))
			ereport(ERROR,
					(errcode(ERRCODE_DATATYPE_MISMATCH),
					 errmsg("cluster query result does not match the expected row type"),
					 errdetail("Column %d has an unexpected type.", i + 1)));
	}
	pq_getmsgend(msg);
	result->described = true;
}

/*
 * Both ends run the same binary.  Once we have checked every type we can
 * transfer heap tuples directly.  Flatten external values here: a TOAST
 * pointer is only meaningful in the database that produced it.  Avoid
 * type I/O, which can also depend on client encoding and session settings.
 */
static bool
send_cluster_row(TupleTableSlot *slot, DestReceiver *self)
{
	HeapTuple	tuple;
	int			rc;

	slot_getallattrs(slot);
	tuple = toast_build_flattened_tuple(slot->tts_tupleDescriptor,
										slot->tts_values, slot->tts_isnull);
	rc = pq_putmessage(CLUSTER_TUPLE, (char *) tuple->t_data, tuple->t_len);
	heap_freetuple(tuple);
	return rc == 0;
}

static void
receive_row(StringInfo msg, ClusterResult *result)
{
	HeapTupleData tuple = {0};

	if (!result->described)
		elog(ERROR, "unexpected cluster query data row");

	/* The one-byte protocol tag leaves the tuple payload unaligned. */
	tuple.t_len = msg->len - msg->cursor;
	tuple.t_data = palloc(tuple.t_len);
	memcpy(tuple.t_data, pq_getmsgbytes(msg, tuple.t_len), tuple.t_len);
	tuplestore_puttuple(result->store, &tuple);
	pfree(tuple.t_data);
}

static void
receive_cluster_result(shm_mq_handle *queue, ClusterRequest *request,
					   ClusterResult *result)
{
	MemoryContext msgcontext = AllocSetContextCreate(CurrentMemoryContext,
													 "cluster query message",
													 ALLOCSET_DEFAULT_SIZES);

	for (;;)
	{
		StringInfoData msg;
		Size		len;
		void	   *data;
		MemoryContext oldcontext;

		CHECK_FOR_INTERRUPTS();
		if (shm_mq_receive(queue, &len, &data, false) != SHM_MQ_SUCCESS)
			break;
		initReadOnlyStringInfo(&msg, data, len);
		switch (pq_getmsgbyte(&msg))
		{
			case CLUSTER_DESC:
				receive_description(&msg, result);
				break;
			case CLUSTER_TUPLE:
				receive_row(&msg, result);
				break;
			case PqMsg_CommandComplete:
				result->tag = pstrdup(pq_getmsgrawstring(&msg));
				break;
			case PqMsg_ErrorResponse:
			case PqMsg_NoticeResponse:
				{
					ErrorData	edata;

					oldcontext = MemoryContextSwitchTo(msgcontext);
					pq_parse_errornotice(&msg, &edata);
					edata.elevel = Min(edata.elevel, ERROR);
					edata.cursorpos = 0;
					ThrowErrorData(&edata);
					MemoryContextSwitchTo(oldcontext);
					MemoryContextReset(msgcontext);
					break;
				}
			case PqMsg_ParameterStatus:
			case PqMsg_NotificationResponse:
				break;
			default:
				elog(ERROR, "unexpected message from cluster query worker");
		}
	}
	MemoryContextDelete(msgcontext);
	if (!result->tag)
		ereport(ERROR,
				(errcode(request->function == F_PG_CLUSTER_EXEC ?
						 ERRCODE_TRANSACTION_RESOLUTION_UNKNOWN : ERRCODE_CONNECTION_FAILURE),
				 errmsg("cluster query worker exited without reporting completion"),
				 errhint("Check the outcome in the target database before retrying.")));
}

/* Release a worker even if the caller is terminated while waiting. */
static void
stop_cluster_worker(int code, Datum arg)
{
	ClusterWorker *worker = (ClusterWorker *) DatumGetPointer(arg);

	if (!worker->handle)
		return;
	TerminateBackgroundWorker(worker->handle);

	/*
	 * Do not return control to a caller that can retry while the worker might
	 * still commit.  Detach before waiting: even an error report could
	 * otherwise block on a full queue.  During process exit the DSM detach
	 * callback handles detachment and there is no caller.
	 */
	if (!proc_exit_inprogress)
	{
		HOLD_INTERRUPTS();
		shm_mq_detach(worker->queue);
		WaitForBackgroundWorkerShutdown(worker->handle);
		RESUME_INTERRUPTS();
	}
}

/*
 * Keep the DSM and worker handle live while draining the response.  A
 * target can block writing a single row larger than the queue, so never
 * wait for shutdown before consuming the messages.
 */
static void
run_cluster_request(ClusterRequest *request, const char *database,
					const char *sql, ClusterResult *result)
{
	BackgroundWorker worker = {0};
	ClusterWorker *state;
	HeapTuple	dbtuple;
	dsm_segment *seg;
	ClusterRequest *shared;
	shm_mq	   *mq;
	Size		len = strlen(sql) + 1;

	if (!IsUnderPostmaster || !AmRegularBackendProcess() || RecoveryInProgress())
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cluster calls require a client session on a primary server")));
	check_cluster_access(request->function);
	request->row_security = row_security;
	if (request->function != F_PG_CLUSTER_EXEC || request->lock_timeout < 0)
		request->lock_timeout = LockTimeout > 0 ? LockTimeout : -1;
	if (strlen(database) >= NAMEDATALEN)
		ereport(ERROR,
				(errcode(ERRCODE_NAME_TOO_LONG),
				 errmsg("database name too long")));
	request->role = GetUserId();
	request->database = get_database_oid(database, false);
	request->self = (request->database == MyDatabaseId);
	dbtuple = SearchSysCache1(DATABASEOID, ObjectIdGetDatum(request->database));
	if (!HeapTupleIsValid(dbtuple))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_DATABASE),
				 errmsg("database \"%s\" does not exist", database)));
	if (((Form_pg_database) GETSTRUCT(dbtuple))->encoding != GetDatabaseEncoding())
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cluster calls require matching database encodings")));
	ReleaseSysCache(dbtuple);

	request->queue_offset = MAXALIGN(add_size(sizeof(ClusterRequest), len));
	seg = dsm_create(add_size(request->queue_offset, CLUSTER_QUEUE_SIZE), 0);
	shared = dsm_segment_address(seg);
	memcpy(shared, request, sizeof(ClusterRequest));
	memcpy(shared + 1, sql, len);
	mq = shm_mq_create((char *) shared + request->queue_offset, CLUSTER_QUEUE_SIZE);
	shm_mq_set_receiver(mq, MyProc);
	state = palloc0_object(ClusterWorker);
	state->queue = shm_mq_attach(mq, seg, NULL);

	worker.bgw_flags = BGWORKER_SHMEM_ACCESS | BGWORKER_BACKEND_DATABASE_CONNECTION;
	worker.bgw_start_time = BgWorkerStart_RecoveryFinished;
	worker.bgw_restart_time = BGW_NEVER_RESTART;
	worker.bgw_main_arg = UInt32GetDatum(dsm_segment_handle(seg));
	worker.bgw_notify_pid = MyProcPid;
	strcpy(worker.bgw_library_name, "postgres");
	strcpy(worker.bgw_function_name, "ClusterWorkerMain");
	strcpy(worker.bgw_type, "cluster query worker");
	snprintf(worker.bgw_name, BGW_MAXLEN, "cluster query worker for PID %d", MyProcPid);

	PG_ENSURE_ERROR_CLEANUP(stop_cluster_worker, PointerGetDatum(state));
	{
		if (!RegisterDynamicBackgroundWorker(&worker, &state->handle))
			ereport(ERROR,
					(errcode(ERRCODE_INSUFFICIENT_RESOURCES),
					 errmsg("could not register cluster query worker"),
					 errhint("You might need to increase \"max_worker_processes\".")));
		shm_mq_set_handle(state->queue, state->handle);
		receive_cluster_result(state->queue, request, result);
		WaitForBackgroundWorkerShutdown(state->handle);
	}
	PG_END_ENSURE_ERROR_CLEANUP(stop_cluster_worker, PointerGetDatum(state));

	shm_mq_detach(state->queue);
	dsm_detach(seg);
	pfree(state->handle);
	pfree(state);
}

static int
cluster_timeout(FunctionCallInfo fcinfo, int arg)
{
	int			value;
	char	   *s;

	if (PG_ARGISNULL(arg))
		return -1;
	s = text_to_cstring(PG_GETARG_TEXT_PP(arg));
	if (!parse_int(s, &value, GUC_UNIT_MS, NULL) || value < 0)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("invalid timeout: \"%s\"", s)));
	return value;
}

Datum
pg_cluster_exec(PG_FUNCTION_ARGS)
{
	ClusterRequest request = {0};
	ClusterResult result = {0};

	if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
		PG_RETURN_NULL();
	PreventCommandIfReadOnly("pg_cluster_exec()");
	request.function = F_PG_CLUSTER_EXEC;
	request.lock_timeout = cluster_timeout(fcinfo, 2);
	request.statement_timeout = cluster_timeout(fcinfo, 3);
	run_cluster_request(&request, text_to_cstring(PG_GETARG_TEXT_PP(0)),
						text_to_cstring(PG_GETARG_TEXT_PP(1)), &result);
	PG_RETURN_TEXT_P(cstring_to_text(result.tag));
}

static Datum
cluster_rows(FunctionCallInfo fcinfo, ClusterRequest *request, const char *query)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	ClusterResult result = {0};

	InitMaterializedSRF(fcinfo, MAT_SRF_USE_EXPECTED_DESC | MAT_SRF_BLESS);
	result.desc = rsinfo->setDesc;
	result.store = rsinfo->setResult;
	run_cluster_request(request, text_to_cstring(PG_GETARG_TEXT_PP(0)), query, &result);
	PG_RETURN_NULL();
}

Datum
pg_cluster_query(PG_FUNCTION_ARGS)
{
	ClusterRequest request = {0};

	request.function = F_PG_CLUSTER_QUERY;
	return cluster_rows(fcinfo, &request, text_to_cstring(PG_GETARG_TEXT_PP(1)));
}

/* Never let a concurrent index operation wait for its caller's snapshot. */
static bool
cluster_command_allowed(Node *stmt, bool self)
{
	bool		concurrent = false;

	if (IsA(stmt, InsertStmt) || IsA(stmt, UpdateStmt) ||
		IsA(stmt, DeleteStmt) || IsA(stmt, MergeStmt))
		return true;

	if (IsA(stmt, ReindexStmt))
	{
		ReindexStmt *reindex = (ReindexStmt *) stmt;

		if (reindex->kind != REINDEX_OBJECT_INDEX)
			return false;
		foreach_node(DefElem, option, reindex->params)
			if (strcmp(option->defname, "concurrently") == 0)
			concurrent = defGetBoolean(option);
	}
	else if (IsA(stmt, DropStmt) && ((DropStmt *) stmt)->removeType == OBJECT_INDEX)
		concurrent = ((DropStmt *) stmt)->concurrent;
	else
		return false;

	if (concurrent && self)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cannot run concurrent index maintenance in the calling database"),
				 errhint("Issue the command directly or call from another database.")));
	return true;
}

/*
 * Like exec_simple_query, keep the plan outside the transaction context
 * and run the portal at top level.  Concurrent index maintenance can
 * commit and start transactions while the portal is running.
 */
static void
execute_cluster_query(ClusterRequest *request, QueryCompletion *qc)
{
	const char *sql = (char *) (request + 1);
	bool		rows = request->function != F_PG_CLUSTER_EXEC;
	List	   *statements;
	RawStmt    *raw;
	List	   *queries;
	List	   *plans;
	Portal		portal;
	DestReceiver receiver = *None_Receiver;
	MemoryContext oldcontext;
	bool		need_snapshot;

	oldcontext = MemoryContextSwitchTo(MessageContext);
	debug_query_string = sql;
	pgstat_report_activity(STATE_RUNNING, sql);
	statements = pg_parse_query(sql);
	(void) LogSimpleQuery(sql, statements);
	if (list_length(statements) != 1)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cluster calls require exactly one statement")));
	raw = linitial_node(RawStmt, statements);
	if (rows ? !IsA(raw->stmt, SelectStmt) :
		!cluster_command_allowed(raw->stmt, request->self))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("unsupported statement for %s", get_func_name(request->function))));

	need_snapshot = analyze_requires_snapshot(raw);
	if (need_snapshot)
		PushActiveSnapshot(GetTransactionSnapshot());
	queries = pg_analyze_and_rewrite_fixedparams(raw, sql, NULL, 0, NULL);
	plans = pg_plan_queries(queries, sql, 0, NULL);
	if (need_snapshot)
		PopActiveSnapshot();

	if (rows && (list_length(plans) != 1 ||
				 !CommandIsReadOnly(linitial_node(PlannedStmt, plans))))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cluster queries must be read-only")));

	portal = CreatePortal("", true, true);
	portal->visible = false;
	PortalDefineQuery(portal, NULL, sql, CreateCommandTag(raw->stmt), plans, NULL);
	PortalStart(portal, NULL, 0, InvalidSnapshot);
	if (rows)
	{
		send_cluster_description(portal->tupDesc);
		receiver.mydest = DestTupleQueue;
		receiver.receiveSlot = send_cluster_row;
	}
	else if (portal->tupDesc)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("pg_cluster_exec cannot return rows")));
	MemoryContextSwitchTo(oldcontext);

	PortalRun(portal, FETCH_ALL, true, &receiver, &receiver, qc);
	PortalDrop(portal, false);
}

void
ClusterWorkerMain(Datum main_arg)
{
	dsm_segment *seg;
	ClusterRequest *request;
	shm_mq	   *mq;
	QueryCompletion qc;

	seg = dsm_attach(DatumGetUInt32(main_arg));
	if (!seg)
		return;
	request = dsm_segment_address(seg);
	mq = (shm_mq *) ((char *) request + request->queue_offset);
	shm_mq_set_sender(mq, MyProc);
	pq_redirect_to_shm_mq(seg, shm_mq_attach(mq, seg, NULL));
	BackgroundWorkerUnblockSignals();

	/*
	 * A lock wait here can involve the caller, which waits on the queue
	 * outside the deadlock detector.  Bound waits even during startup.
	 * Explicit server, database and role settings take precedence.
	 */
	SetConfigOption("lock_timeout", "30s", PGC_USERSET, PGC_S_DYNAMIC_DEFAULT);
	BackgroundWorkerInitializeConnectionByOid(request->database, request->role, 0);
	MessageContext = AllocSetContextCreate(TopMemoryContext,
										   "MessageContext", ALLOCSET_DEFAULT_SIZES);
	SetConfigOption("search_path", "pg_catalog", PGC_USERSET, PGC_S_SESSION);
	SetConfigOption("client_encoding", GetDatabaseEncodingName(), PGC_USERSET, PGC_S_SESSION);
	if (!request->row_security)
		SetConfigOption("row_security", "off", PGC_USERSET, PGC_S_SESSION);
	if (request->lock_timeout >= 0)
		SetConfigOption("lock_timeout", psprintf("%d", request->lock_timeout),
						PGC_USERSET, PGC_S_SESSION);
	if (request->function == F_PG_CLUSTER_EXEC && request->statement_timeout >= 0)
		SetConfigOption("statement_timeout", psprintf("%d", request->statement_timeout),
						PGC_USERSET, PGC_S_SESSION);

	SetCurrentStatementStartTimestamp();
	StartTransactionCommand();
	if (StatementTimeout > 0)
		enable_timeout_after(STATEMENT_TIMEOUT, StatementTimeout);
	if (request->function != F_PG_CLUSTER_EXEC)
		XactReadOnly = true;
	check_cluster_access(request->function);

	InitializeQueryCompletion(&qc);
	execute_cluster_query(request, &qc);

	/* Match finish_xact_command, including synchronous commit semantics. */
	if (get_timeout_active(STATEMENT_TIMEOUT))
		disable_timeout(STATEMENT_TIMEOUT, false);
	CommitTransactionCommand();

	/* SyncRepWaitForLSN can suppress acknowledgement during shutdown. */
	EndCommand(&qc, whereToSendOutput, false);
}
