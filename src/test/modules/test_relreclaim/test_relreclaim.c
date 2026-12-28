/*--------------------------------------------------------------------------
 *
 * test_relreclaim.c
 *		Test harness for RelReclaimTryFreeSpace() ENOSPC reclamation
 *
 * Copyright (c) 2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *		src/test/modules/test_relreclaim/test_relreclaim.c
 *
 *--------------------------------------------------------------------------
 */
#include "postgres.h"

#include <errno.h>

#include "access/htup_details.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "storage/relreclaim.h"
#include "utils/builtins.h"

PG_MODULE_MAGIC;

PG_FUNCTION_INFO_V1(test_relreclaim_try_free_space);

/*
 * Direct wrapper around RelReclaimTryFreeSpace() for deterministic testing of
 * bounded reclamation, critical-section safety, attempt caps, and errno
 * preservation without injecting fake errors into production storage paths.
 */
Datum
test_relreclaim_try_free_space(PG_FUNCTION_ARGS)
{
	Oid			spcOid;
	char	   *target_path = NULL;
	int64		needed_bytes;
	int			attempts;
	bool		in_crit;
	bool		retried;
	int			saved_errno;
	TupleDesc	tupdesc;
	Datum		values[3];
	bool		nulls[3] = {false, false, false};
	HeapTuple	tuple;

	if (PG_ARGISNULL(0) || PG_ARGISNULL(2) || PG_ARGISNULL(3) || PG_ARGISNULL(4))
		ereport(ERROR,
				errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
				errmsg("non-null arguments required for spc_oid, needed_bytes, attempts, and in_crit_section"));

	spcOid = PG_GETARG_OID(0);
	if (!PG_ARGISNULL(1))
		target_path = text_to_cstring(PG_GETARG_TEXT_PP(1));
	needed_bytes = PG_GETARG_INT64(2);
	attempts = PG_GETARG_INT32(3);
	in_crit = PG_GETARG_BOOL(4);

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");

	/*
	 * Run RelReclaimTryFreeSpace() with errno = ENOSPC, optionally inside a
	 * real critical section to exercise critical-section safety and the
	 * tighter critical-section retry cap.
	 */
	errno = ENOSPC;
	if (in_crit)
		START_CRIT_SECTION();

	retried = RelReclaimTryFreeSpace(spcOid, target_path, needed_bytes,
									 &attempts);
	saved_errno = errno;

	if (in_crit)
		END_CRIT_SECTION();

	values[0] = BoolGetDatum(retried);
	values[1] = Int32GetDatum(attempts);
	values[2] = BoolGetDatum(saved_errno == ENOSPC);

	tuple = heap_form_tuple(tupdesc, values, nulls);
	PG_RETURN_DATUM(HeapTupleGetDatum(tuple));
}
