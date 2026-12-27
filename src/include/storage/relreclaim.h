/*-------------------------------------------------------------------------
 *
 * relreclaim.h
 *	  Asynchronous background reclamation of unlinked relation segments.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * src/include/storage/relreclaim.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef RELRECLAIM_H
#define RELRECLAIM_H

#include "c.h"
#include "storage/relfilelocator.h"
#include "storage/shmem.h"

/*
 * Prefix for deferred-reclaim batch directories inside each tablespace's
 * pgsql_tmp/ directory.  Because it begins with PG_TEMP_FILE_PREFIX and
 * resides inside PG_TEMP_FILES_DIR ("pgsql_tmp"), existing backup and
 * verification tools (pg_basebackup, pg_checksums, pg_rewind, etc.) skip it
 * without modification.
 */
#define PG_RELRECLAIM_DIR_PREFIX		"pgsql_tmpdrop."
#define PG_RELRECLAIM_READY_FILE		"ready"

/* GUCs */
extern PGDLLIMPORT bool defer_relation_unlink;
extern PGDLLIMPORT int defer_relation_unlink_min_size;
extern PGDLLIMPORT int defer_relation_unlink_chunk_size;
extern PGDLLIMPORT int defer_relation_unlink_duty_pct;

/* ShmemCallbacks declared via storage/subsystems.h */
extern const ShmemCallbacks RelReclaimShmemCallbacks;

/* Auxiliary process entry point */
pg_noreturn extern void RelReclaimMain(const void *startup_data,
									   size_t startup_data_len);

/* Detachment batch API called by smgr.c / md.c */
extern bool RelReclaimCanDefer(RelFileLocatorBackend rlocator, bool isRedo);
extern void RelReclaimBatchStart(void);
extern bool RelReclaimDetachSegment(Oid spcOid, const char *src_path,
									int64 file_size);
extern void RelReclaimBatchFinish(void);
extern void RelReclaimNoteSyncFallback(void);

/* Coordination API for startup, DROP TABLESPACE, ENOSPC recovery, and SQL drain */
extern void RelReclaimNoteStartupWorkFound(void);
extern void RelReclaimScanForPendingAtStartup(void);
extern bool RelReclaimHasPendingWork(void);
extern void RelReclaimDrainTablespace(Oid spcOid, bool isRedo);
extern void RelReclaimDrainAll(void);
extern bool RelReclaimTryFreeSpace(Oid spcOid);

#endif							/* RELRECLAIM_H */
