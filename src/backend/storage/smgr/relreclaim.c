/*-------------------------------------------------------------------------
 *
 * relreclaim.c
 *	  Asynchronous background reclamation of unlinked relation segments.
 *
 * Instead of running synchronous truncate(2) + unlink(2) on every segment of
 * a dropped or truncated relation inside post-commit smgrDoPendingDeletes()
 * or the standby startup process, mdunlinkfork() can detach segments via
 * rename(2) into a per-tablespace batch directory under pgsql_tmp/:
 *
 *     base/pgsql_tmp/pgsql_tmpdrop.<startup_id>.<batch_id>/
 *     pg_tblspc/<oid>/<ver>/pgsql_tmp/pgsql_tmpdrop.<startup_id>.<batch_id>/
 *
 * After fsyncing the batch directory, pgsql_tmp/, and touched source database
 * directories, RelReclaimBatchFinish() publishes the batch by creating a
 * zero-byte "ready" marker file inside the batch directory (avoiding
 * directory renames, which Windows NTFS forbids when another process still
 * holds an open handle on a detached segment) and wakes the relation
 * reclaimer auxiliary process (RelReclaimMain).
 *
 * RelReclaimMain runs on both primaries and physical standbys whenever
 * defer_relation_unlink is enabled, without consuming a max_worker_processes
 * slot.  For each detached segment file it preserves PostgreSQL's
 * truncate-before-unlink invariant (bug #16663) with optional chunked tail
 * truncation and duty-cycle pacing so background space reclamation does not
 * disturb foreground I/O.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/storage/smgr/relreclaim.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "access/htup_details.h"
#include "access/xlog.h"
#include "catalog/catalog.h"
#include "catalog/pg_tablespace_d.h"
#include "commands/tablespace.h"
#include "common/file_utils.h"
#include "funcapi.h"
#include "libpq/pqsignal.h"
#include "miscadmin.h"
#include "pgstat.h"
#include "port/atomics.h"
#include "portability/instr_time.h"
#include "postmaster/auxprocess.h"
#include "postmaster/interrupt.h"
#include "postmaster/startup.h"
#include "storage/condition_variable.h"
#include "storage/fd.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "storage/lwlock.h"
#include "storage/proc.h"
#include "storage/procsignal.h"
#include "storage/relreclaim.h"
#include "storage/shmem.h"
#include "storage/spin.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"
#include "utils/guc.h"
#include "utils/hsearch.h"
#include "utils/injection_point.h"
#include "utils/memutils.h"
#include "utils/resowner.h"
#include "utils/timestamp.h"
#include "utils/wait_event.h"

/* GUCs */
bool		defer_relation_unlink = false;
int			defer_relation_unlink_min_size = 1024;	/* kB (1MB) */
int			defer_relation_unlink_chunk_size = 65536;	/* kB (64MB) */
int			defer_relation_unlink_duty_pct = 50;

/* Tri-state result for directory/tablespace scans */
typedef enum RelReclaimScanStatus
{
	RELRECLAIM_SCAN_EMPTY = 0,
	RELRECLAIM_SCAN_WORK,
	RELRECLAIM_SCAN_ERROR,
} RelReclaimScanStatus;

/* Outcome for reclaiming a single detached file */
typedef enum RelReclaimFileStatus
{
	RELRECLAIM_FILE_REMOVED = 0,
	RELRECLAIM_FILE_GONE,
	RELRECLAIM_FILE_INTERRUPTED,
	RELRECLAIM_FILE_ERROR,
} RelReclaimFileStatus;

/* Shared-memory control block (all fields protected by mutex) */
typedef struct RelReclaimCtlData
{
	slock_t		mutex;
	uint64		startup_id;
	uint64		next_batch_id;
	pid_t		worker_pid;
	ProcNumber	worker_procno;
	int32		active_producers;
	bool		reclaiming;
	pid_t		reclaimer_pid;
	Oid			reclaiming_spc_oid;
	bool		startup_scanned;
	bool		work_pending;
	bool		last_pass_error;
	uint64		pass_gen;
	uint64		spc_pass_gen;
	Oid			last_spc_pass_oid;
	bool		last_spc_pass_error;
	pg_atomic_uint32 worker_needed; /* lock-free read by postmaster */
	Oid			drain_spc_oid;
	int32		drain_all_waiters;
	bool		drain_all;
	ConditionVariable drain_cv;

	int64		pending_files;
	int64		pending_bytes;
	int64		reclaimed_files;
	int64		reclaimed_bytes;
	int64		batches_enqueued;
	int64		batches_completed;
	int64		trunc_time_us;
	int64		unlink_time_us;
	int64		sync_fallback_files;
} RelReclaimCtlData;

static RelReclaimCtlData *RelReclaimCtl = NULL;
static bool relreclaim_startup_found_pending = false;

/* Per-backend detachment batch state */
#define RELRECLAIM_MAX_BATCH_ENTRIES	16
#define RELRECLAIM_MAX_SRC_DIRS			16

typedef struct RelReclaimBatchEntry
{
	bool		in_use;
	Oid			spcOid;
	char		ts_tmpdir[MAXPGPATH];
	char		batch_dir[MAXPGPATH];
	int			nsrc_dirs;
	char		src_dirs[RELRECLAIM_MAX_SRC_DIRS][MAXPGPATH];
	int64		nfiles;
	int64		nbytes;
	uint64		file_seq;
} RelReclaimBatchEntry;

static int	relreclaim_batch_depth = 0;
static bool relreclaim_producer_registered = false;
static bool relreclaim_exit_hook_registered = false;
static RelReclaimBatchEntry relreclaim_batches[RELRECLAIM_MAX_BATCH_ENTRIES];

/* Shmem callbacks */
static void RelReclaimShmemRequest(void *arg);
static void RelReclaimShmemInit(void *arg);

const ShmemCallbacks RelReclaimShmemCallbacks = {
	.request_fn = RelReclaimShmemRequest,
	.init_fn = RelReclaimShmemInit,
};

/* Internal helpers */
static bool relreclaim_build_ts_tmpdir(Oid spcOid, char *buf, size_t buflen);
static void relreclaim_wakeup_worker(bool set_work_pending);
static bool relreclaim_is_urgent(Oid cur_spc_oid);
static bool relreclaim_other_spc_urgent(Oid cur_spc_oid);
static void relreclaim_release_reclaiming_lock(void);
static void relreclaim_check_interrupts(void);
static void relreclaim_publish_entry(RelReclaimBatchEntry *entry);
static RelReclaimFileStatus relreclaim_reclaim_file(const char *path,
													Oid cur_spc_oid,
													bool urgent,
													bool count_stats);
static RelReclaimScanStatus relreclaim_drain_batch_dir(const char *dir_path,
													   Oid cur_spc_oid,
													   bool urgent,
													   bool count_stats);
static RelReclaimScanStatus relreclaim_scan_tmpdir(const char *ts_tmpdir,
												   Oid cur_spc_oid,
												   uint64 cur_startup_id,
												   uint64 safe_staging_max_batch,
												   bool urgent,
												   bool only_check);
static RelReclaimScanStatus relreclaim_scan_all_tmpdirs(uint64 cur_startup_id,
														uint64 safe_staging_max_batch,
														bool urgent,
														Oid filter_spc_oid,
														bool only_check);
static void relreclaim_seed_recovered_stats(uint64 cur_startup_id);
static RelReclaimScanStatus relreclaim_drain_inline(Oid spcOid,
													uint64 cur_startup_id,
													int32 my_active);
static void relreclaim_process_interrupts(void);
static void relreclaim_worker_onexit(int code, Datum arg);
static void relreclaim_producer_onexit(int code, Datum arg);

static void
RelReclaimShmemRequest(void *arg)
{
	ShmemRequestStruct(.name = "Relation Reclaim Control",
					   .size = sizeof(RelReclaimCtlData),
					   .ptr = (void **) &RelReclaimCtl,
		);
}

static void
RelReclaimShmemInit(void *arg)
{
	memset(RelReclaimCtl, 0, sizeof(RelReclaimCtlData));
	SpinLockInit(&RelReclaimCtl->mutex);
	RelReclaimCtl->startup_id = ((uint64) GetCurrentTimestamp() << 16) ^
		(uint64) (uint32) MyProcPid;
	if (RelReclaimCtl->startup_id == 0)
		RelReclaimCtl->startup_id = 1;
	RelReclaimCtl->next_batch_id = 1;
	RelReclaimCtl->worker_pid = 0;
	RelReclaimCtl->worker_procno = INVALID_PROC_NUMBER;
	RelReclaimCtl->active_producers = 0;
	RelReclaimCtl->reclaiming = false;
	RelReclaimCtl->reclaimer_pid = 0;
	RelReclaimCtl->reclaiming_spc_oid = InvalidOid;
	RelReclaimCtl->startup_scanned = false;
	RelReclaimCtl->work_pending = relreclaim_startup_found_pending;
	RelReclaimCtl->last_pass_error = false;
	RelReclaimCtl->pass_gen = 0;
	RelReclaimCtl->spc_pass_gen = 0;
	RelReclaimCtl->last_spc_pass_oid = InvalidOid;
	RelReclaimCtl->last_spc_pass_error = false;
	pg_atomic_init_u32(&RelReclaimCtl->worker_needed,
					   relreclaim_startup_found_pending ? 1 : 0);
	relreclaim_startup_found_pending = false;
	RelReclaimCtl->drain_spc_oid = InvalidOid;
	RelReclaimCtl->drain_all_waiters = 0;
	RelReclaimCtl->drain_all = false;
	ConditionVariableInit(&RelReclaimCtl->drain_cv);
}

static void
relreclaim_check_interrupts(void)
{
	if (AmStartupProcess())
		ProcessStartupProcInterrupts();
	else if (!AmRelReclaimerProcess())
		CHECK_FOR_INTERRUPTS();
}

static void
relreclaim_process_interrupts(void)
{
	if (ProcSignalBarrierPending)
		ProcessProcSignalBarrier();

	if (ConfigReloadPending)
	{
		ConfigReloadPending = false;
		ProcessConfigFile(PGC_SIGHUP);
	}
}

static bool
relreclaim_build_ts_tmpdir(Oid spcOid, char *buf, size_t buflen)
{
	int			n;

	if (spcOid == DEFAULTTABLESPACE_OID || spcOid == InvalidOid)
		n = snprintf(buf, buflen, "base/%s", PG_TEMP_FILES_DIR);
	else
		n = snprintf(buf, buflen, "%s/%u/%s/%s",
					 PG_TBLSPC_DIR, spcOid, TABLESPACE_VERSION_DIRECTORY,
					 PG_TEMP_FILES_DIR);

	return (n > 0 && (size_t) n < buflen);
}

static void
relreclaim_wakeup_worker(bool set_work_pending)
{
	ProcNumber	procno;

	if (RelReclaimCtl == NULL)
		return;

	SpinLockAcquire(&RelReclaimCtl->mutex);
	if (set_work_pending)
	{
		RelReclaimCtl->work_pending = true;
		pg_atomic_write_u32(&RelReclaimCtl->worker_needed, 1);
	}
	procno = RelReclaimCtl->worker_procno;
	SpinLockRelease(&RelReclaimCtl->mutex);

	if (procno != INVALID_PROC_NUMBER)
		SetLatch(&GetPGProcByNumber(procno)->procLatch);
}

static bool
relreclaim_is_urgent(Oid cur_spc_oid)
{
	bool		urgent;

	if (RelReclaimCtl == NULL)
		return false;

	SpinLockAcquire(&RelReclaimCtl->mutex);
	urgent = RelReclaimCtl->drain_all ||
		(OidIsValid(cur_spc_oid) &&
		 RelReclaimCtl->drain_spc_oid == cur_spc_oid);
	SpinLockRelease(&RelReclaimCtl->mutex);

	return urgent;
}

/*
 * Check whether an urgent single-tablespace drain is pending for a tablespace
 * other than cur_spc_oid so a paced scan can yield between chunks to service
 * DROP TABLESPACE promptly without disabling pacing on unrelated tablespaces.
 */
static bool
relreclaim_other_spc_urgent(Oid cur_spc_oid)
{
	bool		other_urgent;

	if (RelReclaimCtl == NULL)
		return false;

	SpinLockAcquire(&RelReclaimCtl->mutex);
	other_urgent = !RelReclaimCtl->drain_all &&
		OidIsValid(RelReclaimCtl->drain_spc_oid) &&
		RelReclaimCtl->drain_spc_oid != cur_spc_oid;
	SpinLockRelease(&RelReclaimCtl->mutex);

	return other_urgent;
}

static void
relreclaim_release_reclaiming_lock(void)
{
	bool		released = false;

	if (RelReclaimCtl == NULL)
		return;

	SpinLockAcquire(&RelReclaimCtl->mutex);
	if (RelReclaimCtl->reclaiming &&
		RelReclaimCtl->reclaimer_pid == MyProcPid)
	{
		RelReclaimCtl->reclaiming = false;
		RelReclaimCtl->reclaimer_pid = 0;
		RelReclaimCtl->reclaiming_spc_oid = InvalidOid;
		released = true;
	}
	SpinLockRelease(&RelReclaimCtl->mutex);

	if (released)
		ConditionVariableBroadcast(&RelReclaimCtl->drain_cv);
}

static void
relreclaim_producer_onexit(int code, Datum arg)
{
	if (relreclaim_producer_registered && RelReclaimCtl != NULL)
	{
		ProcNumber	procno;

		SpinLockAcquire(&RelReclaimCtl->mutex);
		if (RelReclaimCtl->active_producers > 0)
			RelReclaimCtl->active_producers--;
		procno = RelReclaimCtl->worker_procno;
		SpinLockRelease(&RelReclaimCtl->mutex);
		relreclaim_producer_registered = false;

		ConditionVariableBroadcast(&RelReclaimCtl->drain_cv);
		if (procno != INVALID_PROC_NUMBER)
			SetLatch(&GetPGProcByNumber(procno)->procLatch);
	}

	relreclaim_batch_depth = 0;
	relreclaim_release_reclaiming_lock();
}

bool
RelReclaimCanDefer(RelFileLocatorBackend rlocator, bool isRedo)
{
	if (!defer_relation_unlink)
		return false;
	if (!IsUnderPostmaster || IsBinaryUpgrade)
		return false;
	if (RelFileLocatorBackendIsTemp(rlocator))
		return false;
	if (rlocator.locator.spcOid == GLOBALTABLESPACE_OID)
		return false;
	if (RelReclaimCtl == NULL)
		return false;

	return true;
}

void
RelReclaimNoteSyncFallback(void)
{
	if (RelReclaimCtl == NULL)
		return;

	SpinLockAcquire(&RelReclaimCtl->mutex);
	RelReclaimCtl->sync_fallback_files++;
	SpinLockRelease(&RelReclaimCtl->mutex);
}

void
RelReclaimBatchStart(void)
{
	/*
	 * Stay completely inert (zero shared-memory or spinlock traffic) until a
	 * segment is actually detached in relreclaim_get_batch_entry().
	 */
	relreclaim_batch_depth++;
}

static RelReclaimBatchEntry *
relreclaim_get_batch_entry(Oid spcOid)
{
	RelReclaimBatchEntry *free_slot = NULL;
	uint64		startup_id;
	uint64		batch_id;
	int			n;
	int			i;

	for (i = 0; i < RELRECLAIM_MAX_BATCH_ENTRIES; i++)
	{
		if (relreclaim_batches[i].in_use)
		{
			if (relreclaim_batches[i].spcOid == spcOid)
				return &relreclaim_batches[i];
		}
		else if (free_slot == NULL)
		{
			free_slot = &relreclaim_batches[i];
		}
	}

	/* If all slots are occupied, publish the first slot and reuse it */
	if (free_slot == NULL)
	{
		relreclaim_publish_entry(&relreclaim_batches[0]);
		free_slot = &relreclaim_batches[0];
	}

	memset(free_slot, 0, sizeof(RelReclaimBatchEntry));
	free_slot->spcOid = spcOid;
	if (!relreclaim_build_ts_tmpdir(spcOid, free_slot->ts_tmpdir,
									sizeof(free_slot->ts_tmpdir)))
		return NULL;

	/* Ensure per-tablespace pgsql_tmp/ exists */
	if (MakePGDirectory(free_slot->ts_tmpdir) < 0 && errno != EEXIST)
	{
		ereport(WARNING,
				(errcode_for_file_access(),
				 errmsg("could not create temporary directory \"%s\": %m",
						free_slot->ts_tmpdir)));
		return NULL;
	}

	if (!relreclaim_exit_hook_registered)
	{
		before_shmem_exit(relreclaim_producer_onexit, (Datum) 0);
		relreclaim_exit_hook_registered = true;
	}

	/*
	 * Register as an active producer atomically with allocating batch_id so
	 * the reclaimer can never observe active_producers == 0 together with a
	 * next_batch_id that already covers this in-progress staging directory.
	 */
	SpinLockAcquire(&RelReclaimCtl->mutex);
	if (!relreclaim_producer_registered)
	{
		RelReclaimCtl->active_producers++;
		relreclaim_producer_registered = true;
	}
	startup_id = RelReclaimCtl->startup_id;
	batch_id = RelReclaimCtl->next_batch_id++;
	SpinLockRelease(&RelReclaimCtl->mutex);

	n = snprintf(free_slot->batch_dir, sizeof(free_slot->batch_dir),
				 "%s/%s" UINT64_FORMAT "." UINT64_FORMAT,
				 free_slot->ts_tmpdir, PG_RELRECLAIM_DIR_PREFIX,
				 startup_id, batch_id);
	if (n < 0 || (size_t) n >= sizeof(free_slot->batch_dir))
	{
		ereport(WARNING,
				(errmsg("relation reclaim batch path exceeds maximum length")));
		return NULL;
	}

	if (MakePGDirectory(free_slot->batch_dir) < 0)
	{
		ereport(WARNING,
				(errcode_for_file_access(),
				 errmsg("could not create relation reclaim batch directory \"%s\": %m",
						free_slot->batch_dir)));
		return NULL;
	}

	free_slot->in_use = true;
	return free_slot;
}

static bool
relreclaim_record_srcdir(RelReclaimBatchEntry *entry, const char *src_path)
{
	char		dirbuf[MAXPGPATH];
	int			i;

	strlcpy(dirbuf, src_path, sizeof(dirbuf));
	get_parent_directory(dirbuf);

	for (i = 0; i < entry->nsrc_dirs; i++)
	{
		if (strcmp(entry->src_dirs[i], dirbuf) == 0)
			return true;
	}

	if (entry->nsrc_dirs < RELRECLAIM_MAX_SRC_DIRS)
	{
		strlcpy(entry->src_dirs[entry->nsrc_dirs], dirbuf, MAXPGPATH);
		entry->nsrc_dirs++;
		return true;
	}

	/* Overflow: fsync this directory right away */
	return (fsync_fname_ext(dirbuf, true, false, WARNING) == 0);
}

/*
 * Detach one relation segment file into the active staging batch directory.
 * Caller MUST have already called register_forget_request() for this segment.
 * Returns true if detached (or already ENOENT), false if caller must fall back
 * to synchronous truncate + unlink.
 */
bool
RelReclaimDetachSegment(Oid spcOid, const char *src_path, int64 file_size)
{
	bool		standalone = (relreclaim_batch_depth == 0);
	RelReclaimBatchEntry *entry;
	char		dst_path[MAXPGPATH];
	int			n;

	if (standalone)
		RelReclaimBatchStart();

	entry = relreclaim_get_batch_entry(spcOid);
	if (entry == NULL)
	{
		RelReclaimNoteSyncFallback();
		if (standalone)
			RelReclaimBatchFinish();
		return false;
	}

	n = snprintf(dst_path, sizeof(dst_path), "%s/" UINT64_FORMAT,
				 entry->batch_dir, ++entry->file_seq);
	if (n < 0 || (size_t) n >= sizeof(dst_path))
	{
		ereport(WARNING,
				(errmsg("relation reclaim segment path exceeds maximum length")));
		RelReclaimNoteSyncFallback();
		if (standalone)
			RelReclaimBatchFinish();
		return false;
	}

	if (rename(src_path, dst_path) < 0)
	{
		int			save_errno = errno;

		if (save_errno == ENOENT)
		{
			struct stat st;

			/*
			 * Confirm src_path itself is gone rather than assuming so; if
			 * dst_path's staging parent disappeared, src_path still exists
			 * and must fall back to synchronous truncate + unlink so it is
			 * never orphaned.
			 */
			if (lstat(src_path, &st) < 0 && errno == ENOENT)
			{
				if (standalone)
					RelReclaimBatchFinish();
				return true;
			}
		}

#ifdef WIN32

		/*
		 * On Windows, rename() fails with EACCES/EBUSY when another process
		 * holds an open handle on the segment.  Fall back silently to
		 * synchronous truncate + unlink.
		 */
		if (save_errno == EACCES || save_errno == EBUSY)
			ereport(DEBUG1,
					(errcode_for_file_access(),
					 errmsg_internal("could not detach relation segment \"%s\" to \"%s\": %m",
									 src_path, dst_path)));
		else
#endif
			ereport(WARNING,
					(errcode_for_file_access(),
					 errmsg("could not detach relation segment \"%s\" to \"%s\": %m",
							src_path, dst_path)));

		RelReclaimNoteSyncFallback();
		if (standalone)
			RelReclaimBatchFinish();
		return false;
	}

	(void) relreclaim_record_srcdir(entry, src_path);
	entry->nfiles++;
	if (file_size > 0)
		entry->nbytes += file_size;

	if (standalone)
		RelReclaimBatchFinish();

	return true;
}

static void
relreclaim_publish_entry(RelReclaimBatchEntry *entry)
{
	char		ready_path[MAXPGPATH * 2];
	int			i;
	int			n;
	int			fd;
	bool		fsync_ok = true;
	bool		publish_ok = false;

	if (!entry->in_use)
		return;

	if (entry->nfiles == 0)
	{
		(void) rmdir(entry->batch_dir);
		entry->in_use = false;
		return;
	}

	/*
	 * Fsync the batch directory, pgsql_tmp/, and all touched source database
	 * directories before publishing the batch so crash recovery never
	 * observes an unpersisted rename or an orphaned batch directory.  If any
	 * fsync fails, fall back to draining the batch synchronously rather than
	 * advertising a durable batch.
	 */
	if (fsync_fname_ext(entry->batch_dir, true, false, WARNING) != 0)
		fsync_ok = false;

	if (fsync_ok && fsync_fname_ext(entry->ts_tmpdir, true, false, WARNING) != 0)
		fsync_ok = false;

	for (i = 0; fsync_ok && i < entry->nsrc_dirs; i++)
	{
		if (fsync_fname_ext(entry->src_dirs[i], true, false, WARNING) != 0)
			fsync_ok = false;
	}

	if (!fsync_ok)
	{
		entry->in_use = false;
		(void) relreclaim_drain_batch_dir(entry->batch_dir, entry->spcOid,
										  true, false);
		return;
	}

	/*
	 * Account the batch before making the ready marker visible so the
	 * reclaimer can never finish a batch before batches_enqueued and
	 * pending_files reflect it.
	 */
	SpinLockAcquire(&RelReclaimCtl->mutex);
	RelReclaimCtl->pending_files += entry->nfiles;
	RelReclaimCtl->pending_bytes += entry->nbytes;
	RelReclaimCtl->batches_enqueued++;
	RelReclaimCtl->work_pending = true;
	pg_atomic_write_u32(&RelReclaimCtl->worker_needed, 1);
	SpinLockRelease(&RelReclaimCtl->mutex);

	/*
	 * Publish by creating a zero-byte "ready" marker inside batch_dir instead
	 * of renaming batch_dir itself.  On Windows NTFS, renaming a directory
	 * fails with EACCES while another process still holds an open handle on
	 * any moved segment inside it, whereas creating a marker file succeeds.
	 * After a crash, startup_id changes so prior-startup batch directories
	 * are reclaimed regardless of whether the marker was fsynced.
	 */
	n = snprintf(ready_path, sizeof(ready_path), "%s/%s",
				 entry->batch_dir, PG_RELRECLAIM_READY_FILE);
	if (n < 0 || (size_t) n >= sizeof(ready_path))
	{
		ereport(WARNING,
				(errmsg("relation reclaim marker path exceeds maximum length")));
	}
	else
	{
		fd = BasicOpenFile(ready_path,
						   O_CREAT | O_WRONLY | O_TRUNC | PG_BINARY);
		if (fd < 0)
		{
			ereport(WARNING,
					(errcode_for_file_access(),
					 errmsg("could not publish relation reclaim batch \"%s\": %m",
							entry->batch_dir)));
		}
		else if (close(fd) != 0)
		{
			ereport(WARNING,
					(errcode_for_file_access(),
					 errmsg("could not close relation reclaim marker \"%s\": %m",
							ready_path)));
			(void) unlink(ready_path);
		}
		else
		{
			publish_ok = true;
		}
	}

	if (!publish_ok)
	{
		/* Roll back the speculative enqueue accounting */
		SpinLockAcquire(&RelReclaimCtl->mutex);
		if (RelReclaimCtl->batches_enqueued > 0)
			RelReclaimCtl->batches_enqueued--;
		if (RelReclaimCtl->pending_files >= entry->nfiles)
			RelReclaimCtl->pending_files -= entry->nfiles;
		else
			RelReclaimCtl->pending_files = 0;
		if (RelReclaimCtl->pending_bytes >= entry->nbytes)
			RelReclaimCtl->pending_bytes -= entry->nbytes;
		else
			RelReclaimCtl->pending_bytes = 0;
		SpinLockRelease(&RelReclaimCtl->mutex);

		/*
		 * Drain synchronously without incrementing background batch counters.
		 * If cleanup fails, the leftover batch dir will still be picked up by
		 * the reclaimer once active_producers reaches 0.
		 */
		entry->in_use = false;
		(void) relreclaim_drain_batch_dir(entry->batch_dir, entry->spcOid,
										  true, false);
		return;
	}

	entry->in_use = false;
	relreclaim_wakeup_worker(true);
}

void
RelReclaimBatchFinish(void)
{
	int			i;

	if (relreclaim_batch_depth <= 0)
		return;

	relreclaim_batch_depth--;

	if (relreclaim_batch_depth > 0)
		return;

	/* Fast path when nothing was detached (always true when disabled) */
	if (!relreclaim_producer_registered)
		return;

	PG_TRY();
	{
		for (i = 0; i < RELRECLAIM_MAX_BATCH_ENTRIES; i++)
		{
			if (relreclaim_batches[i].in_use)
				relreclaim_publish_entry(&relreclaim_batches[i]);
		}
	}
	PG_FINALLY();
	{
		if (RelReclaimCtl != NULL)
		{
			ProcNumber	procno = INVALID_PROC_NUMBER;
			bool		wake_for_exit = false;

			SpinLockAcquire(&RelReclaimCtl->mutex);
			if (RelReclaimCtl->active_producers > 0)
				RelReclaimCtl->active_producers--;
			if (RelReclaimCtl->active_producers == 0 && !defer_relation_unlink)
			{
				procno = RelReclaimCtl->worker_procno;
				wake_for_exit = true;
			}
			SpinLockRelease(&RelReclaimCtl->mutex);
			relreclaim_producer_registered = false;

			ConditionVariableBroadcast(&RelReclaimCtl->drain_cv);
			if (wake_for_exit && procno != INVALID_PROC_NUMBER)
				SetLatch(&GetPGProcByNumber(procno)->procLatch);
		}
		else
		{
			relreclaim_producer_registered = false;
		}
	}
	PG_END_TRY();
}

/*
 * Check if a directory entry name is a reclaim batch directory, and whether
 * it is safe to reclaim right now.
 */
static bool
relreclaim_dir_is_reclaimable(const char *ts_tmpdir, const char *dname,
							  uint64 cur_startup_id,
							  uint64 safe_staging_max_batch)
{
	size_t		pfx_len = strlen(PG_RELRECLAIM_DIR_PREFIX);
	uint64		dir_startup = 0;
	uint64		dir_batch = 0;
	char	   *endp = NULL;
	char	   *endp2 = NULL;
	char		ready_path[MAXPGPATH * 2];
	struct stat st;
	int			n;

	if (strncmp(dname, PG_RELRECLAIM_DIR_PREFIX, pfx_len) != 0)
		return false;

	/*
	 * A batch directory from an earlier postmaster startup is a crash or
	 * restart orphan and always safe to reclaim regardless of whether its
	 * ready marker exists.
	 */
	dir_startup = strtoull(dname + pfx_len, &endp, 10);
	if (endp == dname + pfx_len || *endp != '.')
		return false;
	if (dir_startup != cur_startup_id)
		return true;

	dir_batch = strtoull(endp + 1, &endp2, 10);
	if (endp2 == endp + 1 || *endp2 != '\0')
		return false;

	/*
	 * An unpublished batch directory from the current startup is safe to
	 * reclaim if its batch_id <= safe_staging_max_batch, captured atomically
	 * while active_producers == 0 so no live producer can own it.
	 */
	if (safe_staging_max_batch > 0 && dir_batch > 0 &&
		dir_batch <= safe_staging_max_batch)
		return true;

	/* Otherwise it is reclaimable once its ready marker has been published. */
	n = snprintf(ready_path, sizeof(ready_path), "%s/%s/%s",
				 ts_tmpdir, dname, PG_RELRECLAIM_READY_FILE);
	if (n < 0 || (size_t) n >= sizeof(ready_path))
		return true;

	if (lstat(ready_path, &st) == 0)
		return true;

	/*
	 * Surface non-ENOENT errors (such as EACCES on a broken batch dir) via
	 * relreclaim_drain_batch_dir() rather than silently ignoring them.
	 */
	if (errno != ENOENT)
		return true;

	return false;
}

/*
 * Truncate (preserving bug #16663) and unlink a single detached segment file.
 */
static RelReclaimFileStatus
relreclaim_reclaim_file(const char *path, Oid cur_spc_oid, bool urgent,
						bool count_stats)
{
	struct stat st;
	int64		cur_size = 0;
	int64		unlink_us = 0;
	instr_time	t0,
				t1;
	int			ret;

	if (lstat(path, &st) < 0)
	{
		if (errno == ENOENT)
			return RELRECLAIM_FILE_GONE;
		ereport(WARNING,
				(errcode_for_file_access(),
				 errmsg("could not stat detached relation file \"%s\": %m",
						path)));
		return RELRECLAIM_FILE_ERROR;
	}

	cur_size = (int64) st.st_size;

	/*
	 * Always truncate to 0 at least once before unlink so any backend still
	 * holding an open file descriptor cannot pin disk space (bug #16663),
	 * even if preallocated unwritten extents exist.  Urgency disables chunk
	 * and duty-cycle pacing for the requested tablespace, but never skips
	 * shutdown/barrier/cancel checks, and an unrelated tablespace drain
	 * preempts between chunks rather than unpacing this tablespace.
	 */
	do
	{
		int64		chunk_bytes;
		int64		target;
		int64		truncated;
		int64		step_us;

		if (AmRelReclaimerProcess())
		{
			if (ShutdownRequestPending)
				return RELRECLAIM_FILE_INTERRUPTED;
			relreclaim_process_interrupts();
			if (!urgent)
			{
				if (relreclaim_is_urgent(cur_spc_oid))
					urgent = true;
				else if (relreclaim_other_spc_urgent(cur_spc_oid))
					return RELRECLAIM_FILE_INTERRUPTED;
			}
		}
		else
		{
			relreclaim_check_interrupts();
		}

		chunk_bytes = (int64) defer_relation_unlink_chunk_size * 1024;
		if (urgent || chunk_bytes <= 0 || cur_size <= chunk_bytes)
			target = 0;
		else
			target = cur_size - chunk_bytes;

		INSTR_TIME_SET_CURRENT(t0);
		pgstat_report_wait_start(WAIT_EVENT_DATA_FILE_TRUNCATE);
		ret = pg_truncate(path, (pgoff_t) target);
		pgstat_report_wait_end();
		INSTR_TIME_SET_CURRENT(t1);
		INSTR_TIME_SUBTRACT(t1, t0);
		step_us = (int64) INSTR_TIME_GET_MICROSEC(t1);

		if (ret < 0)
		{
			if (errno == ENOENT)
				return RELRECLAIM_FILE_GONE;
			ereport(WARNING,
					(errcode_for_file_access(),
					 errmsg("could not truncate detached file \"%s\": %m",
							path)));
			return RELRECLAIM_FILE_ERROR;
		}

		truncated = cur_size - target;
		cur_size = target;

		/*
		 * Update byte counters incrementally after each chunk so live
		 * progress stays accurate and mid-file preemption never double-counts
		 * already-truncated bytes.
		 */
		if (count_stats && RelReclaimCtl != NULL &&
			(truncated > 0 || step_us > 0))
		{
			SpinLockAcquire(&RelReclaimCtl->mutex);
			if (truncated > 0)
			{
				RelReclaimCtl->reclaimed_bytes += truncated;
				if (RelReclaimCtl->pending_bytes >= truncated)
					RelReclaimCtl->pending_bytes -= truncated;
				else
					RelReclaimCtl->pending_bytes = 0;
			}
			RelReclaimCtl->trunc_time_us += step_us;
			SpinLockRelease(&RelReclaimCtl->mutex);
		}

		if (!urgent && defer_relation_unlink_duty_pct < 100 &&
			AmRelReclaimerProcess())
		{
			int			duty = defer_relation_unlink_duty_pct;
			long		sleep_ms;

			if (duty < 1)
				duty = 1;
			sleep_ms = (long) ((step_us * (100 - duty)) / (duty * 1000L));
			if (cur_size > 0 && sleep_ms < 1)
				sleep_ms = 1;
			if (sleep_ms > 500)
				sleep_ms = 500;

			if (sleep_ms >= 1)
			{
				ResetLatch(MyLatch);
				if (ShutdownRequestPending ||
					relreclaim_is_urgent(cur_spc_oid) ||
					relreclaim_other_spc_urgent(cur_spc_oid))
					continue;
				(void) WaitLatch(MyLatch,
								 WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
								 sleep_ms,
								 WAIT_EVENT_REL_RECLAIMER_MAIN);
			}
		}
	} while (cur_size > 0);

	INSTR_TIME_SET_CURRENT(t0);
	ret = unlink(path);
	INSTR_TIME_SET_CURRENT(t1);
	INSTR_TIME_SUBTRACT(t1, t0);
	unlink_us = (int64) INSTR_TIME_GET_MICROSEC(t1);

	if (ret < 0)
	{
		if (errno == ENOENT)
			return RELRECLAIM_FILE_GONE;
		ereport(WARNING,
				(errcode_for_file_access(),
				 errmsg("could not remove detached file \"%s\": %m", path)));
		return RELRECLAIM_FILE_ERROR;
	}

	if (count_stats && RelReclaimCtl != NULL)
	{
		SpinLockAcquire(&RelReclaimCtl->mutex);
		RelReclaimCtl->reclaimed_files++;
		if (RelReclaimCtl->pending_files > 0)
			RelReclaimCtl->pending_files--;
		RelReclaimCtl->unlink_time_us += unlink_us;
		SpinLockRelease(&RelReclaimCtl->mutex);
	}

	return RELRECLAIM_FILE_REMOVED;
}

static RelReclaimScanStatus
relreclaim_drain_batch_dir(const char *dir_path, Oid cur_spc_oid,
						   bool urgent, bool count_stats)
{
	DIR		   *dir;
	struct dirent *de;
	bool		completed = true;
	bool		had_error = false;
	bool		did_work = false;

	dir = AllocateDir(dir_path);
	if (dir == NULL)
		return (errno == ENOENT) ? RELRECLAIM_SCAN_EMPTY : RELRECLAIM_SCAN_ERROR;

	while ((de = ReadDirExtended(dir, dir_path, LOG)) != NULL)
	{
		char		fpath[MAXPGPATH * 2];
		int			n;
		RelReclaimFileStatus fstatus;

		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0 ||
			strcmp(de->d_name, PG_RELRECLAIM_READY_FILE) == 0)
			continue;

		if (AmRelReclaimerProcess())
		{
			if (ShutdownRequestPending)
			{
				completed = false;
				break;
			}
			relreclaim_process_interrupts();
			if (!urgent)
			{
				if (relreclaim_is_urgent(cur_spc_oid))
					urgent = true;
				else if (relreclaim_other_spc_urgent(cur_spc_oid))
				{
					completed = false;
					break;
				}
			}
		}
		else
		{
			relreclaim_check_interrupts();
		}

		n = snprintf(fpath, sizeof(fpath), "%s/%s", dir_path, de->d_name);
		if (n < 0 || (size_t) n >= sizeof(fpath))
		{
			ereport(WARNING,
					(errmsg("detached relation path exceeds maximum length in \"%s\"",
							dir_path)));
			completed = false;
			had_error = true;
			continue;
		}

		fstatus = relreclaim_reclaim_file(fpath, cur_spc_oid, urgent,
										  count_stats);
		if (fstatus == RELRECLAIM_FILE_REMOVED)
			did_work = true;
		else if (fstatus == RELRECLAIM_FILE_INTERRUPTED)
		{
			completed = false;
			break;
		}
		else if (fstatus == RELRECLAIM_FILE_ERROR)
		{
			completed = false;
			had_error = true;
		}
	}

	FreeDir(dir);

	if (completed)
	{
		char		ready_path[MAXPGPATH * 2];
		int			rn;

		/*
		 * Remove the ready marker only after all detached segment files have
		 * been reclaimed so an interruption or crash mid-batch leaves the
		 * batch published.
		 */
		rn = snprintf(ready_path, sizeof(ready_path), "%s/%s",
					  dir_path, PG_RELRECLAIM_READY_FILE);
		if (rn > 0 && (size_t) rn < sizeof(ready_path))
		{
			if (unlink(ready_path) < 0 && errno != ENOENT)
			{
				ereport(WARNING,
						(errcode_for_file_access(),
						 errmsg("could not remove relation reclaim marker \"%s\": %m",
								ready_path)));
				had_error = true;
			}
		}

		if (!had_error)
		{
			int			rmdir_ret = rmdir(dir_path);

#ifdef WIN32

			/*
			 * On Windows, another process (such as checkpointer or bgwriter)
			 * may still hold an open handle on a detached segment that we
			 * just truncated and unlinked (leaving it STATUS_DELETE_PENDING),
			 * causing rmdir() to fail with ENOTEMPTY or EACCES.  Emit a
			 * non-blocking SMGRRELEASE barrier (never calling
			 * WaitForProcSignalBarrier() here so RelReclaimMain can never
			 * deadlock against a backend holding an LWLock) and retry briefly
			 * after processes drop dangling smgr descriptors.
			 */
			if (rmdir_ret < 0 && (errno == ENOTEMPTY || errno == EACCES))
			{
				int			save_errno = errno;
				int			retries;

				(void) EmitProcSignalBarrier(PROCSIGNAL_BARRIER_SMGRRELEASE);
				for (retries = 0; retries < 10; retries++)
				{
					if (AmRelReclaimerProcess())
					{
						if (ShutdownRequestPending)
							break;
						relreclaim_process_interrupts();
						ResetLatch(MyLatch);
						(void) WaitLatch(MyLatch,
										 WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
										 20L,
										 WAIT_EVENT_REL_RECLAIMER_MAIN);
					}
					else if (InterruptHoldoffCount == 0)
					{
						relreclaim_check_interrupts();
						pg_usleep(20000L);
					}
					else
					{
						break;
					}

					rmdir_ret = rmdir(dir_path);
					if (rmdir_ret == 0 || errno == ENOENT)
					{
						rmdir_ret = 0;
						break;
					}
					save_errno = errno;
					if (save_errno != ENOTEMPTY && save_errno != EACCES)
						break;
				}
				if (rmdir_ret < 0)
					errno = save_errno;
			}
#endif
			if (rmdir_ret == 0)
			{
				did_work = true;
				if (count_stats && RelReclaimCtl != NULL)
				{
					SpinLockAcquire(&RelReclaimCtl->mutex);
					RelReclaimCtl->batches_completed++;
					SpinLockRelease(&RelReclaimCtl->mutex);
				}
			}
			else if (errno != ENOENT)
			{
				ereport(WARNING,
						(errcode_for_file_access(),
						 errmsg("could not remove relation reclaim batch directory \"%s\": %m",
								dir_path)));
				had_error = true;
			}
		}
	}

	if (had_error)
		return RELRECLAIM_SCAN_ERROR;
	return did_work ? RELRECLAIM_SCAN_WORK : RELRECLAIM_SCAN_EMPTY;
}

/*
 * Scan one tablespace's pgsql_tmp/ directory.
 */
static RelReclaimScanStatus
relreclaim_scan_tmpdir(const char *ts_tmpdir, Oid cur_spc_oid,
					   uint64 cur_startup_id, uint64 safe_staging_max_batch,
					   bool urgent, bool only_check)
{
	DIR		   *dir;
	struct dirent *de;
	RelReclaimScanStatus status = RELRECLAIM_SCAN_EMPTY;

	dir = AllocateDir(ts_tmpdir);
	if (dir == NULL)
	{
		if (errno == ENOENT)
			return RELRECLAIM_SCAN_EMPTY;
		ereport(WARNING,
				(errcode_for_file_access(),
				 errmsg("could not open temporary directory \"%s\": %m",
						ts_tmpdir)));
		return RELRECLAIM_SCAN_ERROR;
	}

	if (!only_check && RelReclaimCtl != NULL)
	{
		SpinLockAcquire(&RelReclaimCtl->mutex);
		RelReclaimCtl->reclaiming_spc_oid = cur_spc_oid;
		SpinLockRelease(&RelReclaimCtl->mutex);
	}

	while ((de = ReadDirExtended(dir, ts_tmpdir, LOG)) != NULL)
	{
		char		bpath[MAXPGPATH * 2];
		int			n;
		RelReclaimScanStatus bstatus;

		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
			continue;

		if (!relreclaim_dir_is_reclaimable(ts_tmpdir, de->d_name,
										   cur_startup_id,
										   safe_staging_max_batch))
			continue;

		if (only_check)
		{
			status = RELRECLAIM_SCAN_WORK;
			break;
		}

		if (AmRelReclaimerProcess())
		{
			if (ShutdownRequestPending)
				break;

			relreclaim_process_interrupts();

			if (!urgent && relreclaim_other_spc_urgent(cur_spc_oid))
				break;

			/*
			 * Allow TAP tests to pause reclamation deterministically while a
			 * published batch is sitting in pgsql_tmp/.
			 */
			if (!urgent)
				INJECTION_POINT("relreclaim-before-reclaim", NULL);

			if (ShutdownRequestPending)
				break;
		}
		else
		{
			relreclaim_check_interrupts();
		}

		n = snprintf(bpath, sizeof(bpath), "%s/%s", ts_tmpdir, de->d_name);
		if (n < 0 || (size_t) n >= sizeof(bpath))
		{
			ereport(WARNING,
					(errmsg("relation reclaim batch path exceeds maximum length in \"%s\"",
							ts_tmpdir)));
			status = RELRECLAIM_SCAN_ERROR;
			continue;
		}

		bstatus = relreclaim_drain_batch_dir(bpath, cur_spc_oid, urgent, true);
		if (bstatus == RELRECLAIM_SCAN_ERROR)
			status = RELRECLAIM_SCAN_ERROR;
		else if (bstatus == RELRECLAIM_SCAN_WORK &&
				 status != RELRECLAIM_SCAN_ERROR)
			status = RELRECLAIM_SCAN_WORK;

		if (AmRelReclaimerProcess() && !urgent &&
			relreclaim_other_spc_urgent(cur_spc_oid))
			break;
	}

	if (!only_check && RelReclaimCtl != NULL)
	{
		SpinLockAcquire(&RelReclaimCtl->mutex);
		RelReclaimCtl->reclaiming_spc_oid = InvalidOid;
		SpinLockRelease(&RelReclaimCtl->mutex);
	}

	FreeDir(dir);
	return status;
}

static RelReclaimScanStatus
relreclaim_scan_all_tmpdirs(uint64 cur_startup_id,
							uint64 safe_staging_max_batch,
							bool urgent, Oid filter_spc_oid, bool only_check)
{
	char		ts_tmpdir[MAXPGPATH];
	RelReclaimScanStatus status = RELRECLAIM_SCAN_EMPTY;
	RelReclaimScanStatus s;

	if (!OidIsValid(filter_spc_oid) || filter_spc_oid == DEFAULTTABLESPACE_OID)
	{
		if (relreclaim_build_ts_tmpdir(DEFAULTTABLESPACE_OID, ts_tmpdir,
									   sizeof(ts_tmpdir)))
		{
			s = relreclaim_scan_tmpdir(ts_tmpdir, DEFAULTTABLESPACE_OID,
									   cur_startup_id,
									   safe_staging_max_batch, urgent,
									   only_check);
			if (s == RELRECLAIM_SCAN_ERROR)
				status = RELRECLAIM_SCAN_ERROR;
			else if (s == RELRECLAIM_SCAN_WORK)
			{
				if (only_check)
					return RELRECLAIM_SCAN_WORK;
				if (status != RELRECLAIM_SCAN_ERROR)
					status = RELRECLAIM_SCAN_WORK;
			}
		}
	}

	if (OidIsValid(filter_spc_oid))
	{
		if (filter_spc_oid != DEFAULTTABLESPACE_OID &&
			filter_spc_oid != GLOBALTABLESPACE_OID)
		{
			if (relreclaim_build_ts_tmpdir(filter_spc_oid, ts_tmpdir,
										   sizeof(ts_tmpdir)))
			{
				s = relreclaim_scan_tmpdir(ts_tmpdir, filter_spc_oid,
										   cur_startup_id,
										   safe_staging_max_batch, urgent,
										   only_check);
				if (s == RELRECLAIM_SCAN_ERROR)
					status = RELRECLAIM_SCAN_ERROR;
				else if (s == RELRECLAIM_SCAN_WORK &&
						 status != RELRECLAIM_SCAN_ERROR)
					status = RELRECLAIM_SCAN_WORK;
			}
		}
		return status;
	}

	if (!only_check && AmRelReclaimerProcess() && !urgent &&
		relreclaim_other_spc_urgent(DEFAULTTABLESPACE_OID))
		return status;

	/* Scan all non-default tablespaces in pg_tblspc/ */
	{
		DIR		   *spc_dir;
		struct dirent *spc_de;

		spc_dir = AllocateDir(PG_TBLSPC_DIR);
		if (spc_dir == NULL)
		{
			if (errno != ENOENT)
			{
				ereport(WARNING,
						(errcode_for_file_access(),
						 errmsg("could not open directory \"%s\": %m",
								PG_TBLSPC_DIR)));
				return RELRECLAIM_SCAN_ERROR;
			}
			return status;
		}

		while ((spc_de = ReadDirExtended(spc_dir, PG_TBLSPC_DIR, LOG)) != NULL)
		{
			int			n;
			Oid			cur_spc_oid;
			char	   *endp = NULL;
			unsigned long parsed_oid;

			if (strcmp(spc_de->d_name, ".") == 0 ||
				strcmp(spc_de->d_name, "..") == 0)
				continue;

			parsed_oid = strtoul(spc_de->d_name, &endp, 10);
			cur_spc_oid = (endp != spc_de->d_name && *endp == '\0') ?
				(Oid) parsed_oid : InvalidOid;

			n = snprintf(ts_tmpdir, sizeof(ts_tmpdir), "%s/%s/%s/%s",
						 PG_TBLSPC_DIR, spc_de->d_name,
						 TABLESPACE_VERSION_DIRECTORY, PG_TEMP_FILES_DIR);
			if (n < 0 || (size_t) n >= sizeof(ts_tmpdir))
				continue;

			s = relreclaim_scan_tmpdir(ts_tmpdir, cur_spc_oid,
									   cur_startup_id,
									   safe_staging_max_batch, urgent,
									   only_check);
			if (s == RELRECLAIM_SCAN_ERROR)
				status = RELRECLAIM_SCAN_ERROR;
			else if (s == RELRECLAIM_SCAN_WORK)
			{
				if (only_check)
				{
					FreeDir(spc_dir);
					return RELRECLAIM_SCAN_WORK;
				}
				if (status != RELRECLAIM_SCAN_ERROR)
					status = RELRECLAIM_SCAN_WORK;
			}

			if (!only_check && AmRelReclaimerProcess() && !urgent &&
				relreclaim_other_spc_urgent(cur_spc_oid))
				break;
		}
		FreeDir(spc_dir);
	}

	return status;
}

static bool
relreclaim_dir_is_prior_startup(const char *dname, uint64 cur_startup_id)
{
	size_t		pfx_len = strlen(PG_RELRECLAIM_DIR_PREFIX);
	uint64		dir_startup = 0;
	char	   *endp = NULL;

	if (strncmp(dname, PG_RELRECLAIM_DIR_PREFIX, pfx_len) != 0)
		return false;

	dir_startup = strtoull(dname + pfx_len, &endp, 10);
	if (endp == dname + pfx_len || *endp != '.')
		return false;

	return (dir_startup != cur_startup_id);
}

static void
relreclaim_count_batch_dir(const char *dir_path, int64 *nfiles, int64 *nbytes)
{
	DIR		   *dir;
	struct dirent *de;

	dir = AllocateDir(dir_path);
	if (dir == NULL)
		return;

	while ((de = ReadDirExtended(dir, dir_path, LOG)) != NULL)
	{
		char		fpath[MAXPGPATH * 2];
		struct stat st;
		int			n;

		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0 ||
			strcmp(de->d_name, PG_RELRECLAIM_READY_FILE) == 0)
			continue;

		n = snprintf(fpath, sizeof(fpath), "%s/%s", dir_path, de->d_name);
		if (n < 0 || (size_t) n >= sizeof(fpath))
			continue;

		if (lstat(fpath, &st) == 0 && S_ISREG(st.st_mode))
		{
			(*nfiles)++;
			if (st.st_size > 0)
				(*nbytes) += (int64) st.st_size;
		}
	}

	FreeDir(dir);
}

static void
relreclaim_count_tmpdir(const char *ts_tmpdir, uint64 cur_startup_id,
						int64 *nbatches, int64 *nfiles, int64 *nbytes)
{
	DIR		   *dir;
	struct dirent *de;

	dir = AllocateDir(ts_tmpdir);
	if (dir == NULL)
		return;

	while ((de = ReadDirExtended(dir, ts_tmpdir, LOG)) != NULL)
	{
		char		bpath[MAXPGPATH * 2];
		int			n;

		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
			continue;

		if (!relreclaim_dir_is_prior_startup(de->d_name, cur_startup_id))
			continue;

		n = snprintf(bpath, sizeof(bpath), "%s/%s", ts_tmpdir, de->d_name);
		if (n < 0 || (size_t) n >= sizeof(bpath))
			continue;

		(*nbatches)++;
		relreclaim_count_batch_dir(bpath, nfiles, nbytes);
	}

	FreeDir(dir);
}

/*
 * Seed shared-memory pending counters once per postmaster startup from any
 * pre-restart batch directories still sitting on disk (e.g. after a crash or
 * restart), so pg_get_relation_reclaim_state() reflects recovered backlogs
 * immediately.  Caller must hold the exclusive reclaiming lock.
 */
static void
relreclaim_seed_recovered_stats(uint64 cur_startup_id)
{
	bool		already_scanned;
	char		ts_tmpdir[MAXPGPATH];
	int64		nbatches = 0;
	int64		nfiles = 0;
	int64		nbytes = 0;
	DIR		   *spc_dir;
	struct dirent *spc_de;

	SpinLockAcquire(&RelReclaimCtl->mutex);
	already_scanned = RelReclaimCtl->startup_scanned;
	SpinLockRelease(&RelReclaimCtl->mutex);

	if (already_scanned)
		return;

	if (relreclaim_build_ts_tmpdir(DEFAULTTABLESPACE_OID, ts_tmpdir,
								   sizeof(ts_tmpdir)))
		relreclaim_count_tmpdir(ts_tmpdir, cur_startup_id,
								&nbatches, &nfiles, &nbytes);

	spc_dir = AllocateDir(PG_TBLSPC_DIR);
	if (spc_dir != NULL)
	{
		while ((spc_de = ReadDirExtended(spc_dir, PG_TBLSPC_DIR, LOG)) != NULL)
		{
			int			n;

			if (strcmp(spc_de->d_name, ".") == 0 ||
				strcmp(spc_de->d_name, "..") == 0)
				continue;

			n = snprintf(ts_tmpdir, sizeof(ts_tmpdir), "%s/%s/%s/%s",
						 PG_TBLSPC_DIR, spc_de->d_name,
						 TABLESPACE_VERSION_DIRECTORY, PG_TEMP_FILES_DIR);
			if (n < 0 || (size_t) n >= sizeof(ts_tmpdir))
				continue;

			relreclaim_count_tmpdir(ts_tmpdir, cur_startup_id,
									&nbatches, &nfiles, &nbytes);
		}
		FreeDir(spc_dir);
	}

	SpinLockAcquire(&RelReclaimCtl->mutex);
	if (!RelReclaimCtl->startup_scanned)
	{
		RelReclaimCtl->startup_scanned = true;
		RelReclaimCtl->batches_enqueued += nbatches;
		RelReclaimCtl->pending_files += nfiles;
		RelReclaimCtl->pending_bytes += nbytes;
	}
	SpinLockRelease(&RelReclaimCtl->mutex);
}

static void
relreclaim_worker_onexit(int code, Datum arg)
{
	if (RelReclaimCtl == NULL)
		return;

	SpinLockAcquire(&RelReclaimCtl->mutex);
	if (RelReclaimCtl->worker_pid == MyProcPid)
	{
		RelReclaimCtl->worker_pid = 0;
		RelReclaimCtl->worker_procno = INVALID_PROC_NUMBER;
	}
	if (RelReclaimCtl->reclaiming &&
		RelReclaimCtl->reclaimer_pid == MyProcPid)
	{
		RelReclaimCtl->reclaiming = false;
		RelReclaimCtl->reclaimer_pid = 0;
		RelReclaimCtl->reclaiming_spc_oid = InvalidOid;
	}
	SpinLockRelease(&RelReclaimCtl->mutex);

	ConditionVariableBroadcast(&RelReclaimCtl->drain_cv);
}

/*
 * Acquire exclusive ownership of filesystem reclamation so the auxiliary
 * process and any foreground inline-drain fallback never race on the same
 * batch directory.  Returns true if acquired, false if interrupted/shutdown.
 */
static bool
relreclaim_acquire_reclaiming_lock(void)
{
	for (;;)
	{
		bool		acquired = false;

		if (AmRelReclaimerProcess())
		{
			if (ShutdownRequestPending)
				return false;
			relreclaim_process_interrupts();
		}
		else
		{
			relreclaim_check_interrupts();
		}

		SpinLockAcquire(&RelReclaimCtl->mutex);
		if (!RelReclaimCtl->reclaiming)
		{
			RelReclaimCtl->reclaiming = true;
			RelReclaimCtl->reclaimer_pid = MyProcPid;
			acquired = true;
		}
		SpinLockRelease(&RelReclaimCtl->mutex);

		if (acquired)
			return true;

		ConditionVariableTimedSleep(&RelReclaimCtl->drain_cv, 50,
									WAIT_EVENT_REL_RECLAIMER_DRAIN);
	}
}

/*
 * Main loop for the relation reclaimer auxiliary process.
 */
void
RelReclaimMain(const void *startup_data, size_t startup_data_len)
{
	sigjmp_buf	local_sigjmp_buf;
	MemoryContext context;
	uint64		cur_startup_id;

	Assert(startup_data_len == 0);

	AuxiliaryProcessMainCommon();

	ereport(DEBUG1,
			(errmsg_internal("relation reclaimer started")));

	pqsignal(SIGHUP, SignalHandlerForConfigReload);
	pqsignal(SIGINT, PG_SIG_IGN);
	pqsignal(SIGTERM, SignalHandlerForShutdownRequest);
	/* SIGQUIT handler was already set up by InitPostmasterChild */
	pqsignal(SIGALRM, PG_SIG_IGN);
	pqsignal(SIGPIPE, PG_SIG_IGN);
	pqsignal(SIGUSR1, procsignal_sigusr1_handler);
	pqsignal(SIGUSR2, PG_SIG_IGN);

	on_shmem_exit(relreclaim_worker_onexit, (Datum) 0);

	SpinLockAcquire(&RelReclaimCtl->mutex);
	RelReclaimCtl->worker_pid = MyProcPid;
	RelReclaimCtl->worker_procno = MyProcNumber;
	cur_startup_id = RelReclaimCtl->startup_id;
	SpinLockRelease(&RelReclaimCtl->mutex);

	context = AllocSetContextCreate(TopMemoryContext,
									"Relation Reclaimer",
									ALLOCSET_DEFAULT_SIZES);
	MemoryContextSwitchTo(context);

	if (sigsetjmp(local_sigjmp_buf, 1) != 0)
	{
		error_context_stack = NULL;

		/* Prevent interrupts while cleaning up */
		HOLD_INTERRUPTS();

		/* Report the error to the server log */
		EmitErrorReport();

		/* Release resources we might have acquired */
		relreclaim_release_reclaiming_lock();
		LWLockReleaseAll();
		ConditionVariableCancelSleep();
		pgstat_report_wait_end();
		ReleaseAuxProcessResources(false);
		AtEOXact_Files(false);
		AtEOXact_HashTables(false);

		/*
		 * Return to our top-level context before clearing ErrorContext, then
		 * reset any leaked allocations.
		 */
		MemoryContextSwitchTo(context);
		FlushErrorState();
		MemoryContextReset(context);

		RESUME_INTERRUPTS();

		ResetLatch(MyLatch);
		if (!ShutdownRequestPending)
			(void) WaitLatch(MyLatch,
							 WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
							 1000L,
							 WAIT_EVENT_REL_RECLAIMER_MAIN);
	}

	PG_exception_stack = &local_sigjmp_buf;
	sigprocmask(SIG_SETMASK, &UnBlockSig, NULL);

	for (;;)
	{
		bool		urgent;
		Oid			drain_spc;
		uint64		safe_staging_max_batch;
		RelReclaimScanStatus scan_status = RELRECLAIM_SCAN_EMPTY;
		RelReclaimScanStatus check_status;
		bool		should_exit = false;
		bool		should_continue = false;

		ResetLatch(MyLatch);

		if (ShutdownRequestPending)
			break;

		relreclaim_process_interrupts();

		if (!relreclaim_acquire_reclaiming_lock())
			break;
		ConditionVariableCancelSleep();

		relreclaim_seed_recovered_stats(cur_startup_id);

		SpinLockAcquire(&RelReclaimCtl->mutex);
		RelReclaimCtl->work_pending = false;
		urgent = RelReclaimCtl->drain_all;
		drain_spc = RelReclaimCtl->drain_spc_oid;
		safe_staging_max_batch = (RelReclaimCtl->active_producers == 0 &&
								  RelReclaimCtl->next_batch_id > 1) ?
			(RelReclaimCtl->next_batch_id - 1) : 0;
		SpinLockRelease(&RelReclaimCtl->mutex);

		if (OidIsValid(drain_spc))
		{
			RelReclaimScanStatus spc_check;

			scan_status = relreclaim_scan_all_tmpdirs(cur_startup_id,
													  safe_staging_max_batch,
													  true, drain_spc, false);
			spc_check = relreclaim_scan_all_tmpdirs(cur_startup_id,
													safe_staging_max_batch,
													false, drain_spc, true);
			SpinLockAcquire(&RelReclaimCtl->mutex);
			if (spc_check == RELRECLAIM_SCAN_EMPTY ||
				scan_status == RELRECLAIM_SCAN_ERROR)
			{
				if (RelReclaimCtl->drain_spc_oid == drain_spc)
					RelReclaimCtl->drain_spc_oid = InvalidOid;
			}
			RelReclaimCtl->spc_pass_gen++;
			RelReclaimCtl->last_spc_pass_oid = drain_spc;
			RelReclaimCtl->last_spc_pass_error = (scan_status == RELRECLAIM_SCAN_ERROR);
			SpinLockRelease(&RelReclaimCtl->mutex);

			/*
			 * Wake any DROP TABLESPACE waiter immediately once its target
			 * tablespace is drained, rather than forcing it to wait while we
			 * continue paced reclamation of unrelated tablespaces.
			 */
			ConditionVariableBroadcast(&RelReclaimCtl->drain_cv);
		}

		if (!ShutdownRequestPending)
		{
			RelReclaimScanStatus s2;

			s2 = relreclaim_scan_all_tmpdirs(cur_startup_id,
											 safe_staging_max_batch,
											 urgent, InvalidOid, false);
			if (s2 == RELRECLAIM_SCAN_ERROR)
				scan_status = RELRECLAIM_SCAN_ERROR;
			else if (s2 == RELRECLAIM_SCAN_WORK &&
					 scan_status != RELRECLAIM_SCAN_ERROR)
				scan_status = RELRECLAIM_SCAN_WORK;
		}

		if (ShutdownRequestPending)
		{
			relreclaim_release_reclaiming_lock();
			break;
		}

		/* Re-check if any reclaimable batches remain */
		SpinLockAcquire(&RelReclaimCtl->mutex);
		safe_staging_max_batch = (RelReclaimCtl->active_producers == 0 &&
								  RelReclaimCtl->next_batch_id > 1) ?
			(RelReclaimCtl->next_batch_id - 1) : 0;
		SpinLockRelease(&RelReclaimCtl->mutex);

		check_status = relreclaim_scan_all_tmpdirs(cur_startup_id,
												   safe_staging_max_batch,
												   false, InvalidOid, true);

		if (check_status == RELRECLAIM_SCAN_EMPTY)
		{
			SpinLockAcquire(&RelReclaimCtl->mutex);
			RelReclaimCtl->pass_gen++;
			RelReclaimCtl->last_pass_error = (scan_status == RELRECLAIM_SCAN_ERROR);
			if (!RelReclaimCtl->work_pending &&
				RelReclaimCtl->active_producers == 0)
			{
				RelReclaimCtl->pending_files = 0;
				RelReclaimCtl->pending_bytes = 0;
				if (RelReclaimCtl->drain_all_waiters == 0)
					RelReclaimCtl->drain_all = false;
				RelReclaimCtl->drain_spc_oid = InvalidOid;
				if (!defer_relation_unlink)
				{
					pg_atomic_write_u32(&RelReclaimCtl->worker_needed, 0);
					should_exit = true;
				}
			}
			else if (RelReclaimCtl->work_pending)
			{
				should_continue = true;
			}
			SpinLockRelease(&RelReclaimCtl->mutex);
		}
		else
		{
			bool		drain_spc_empty = false;
			bool		preempted_for_other_spc = false;

			if (OidIsValid(drain_spc) &&
				relreclaim_scan_all_tmpdirs(cur_startup_id,
											safe_staging_max_batch,
											false, drain_spc, true) == RELRECLAIM_SCAN_EMPTY)
				drain_spc_empty = true;

			SpinLockAcquire(&RelReclaimCtl->mutex);
			RelReclaimCtl->pass_gen++;
			RelReclaimCtl->last_pass_error = (scan_status == RELRECLAIM_SCAN_ERROR);
			if (drain_spc_empty && !RelReclaimCtl->work_pending &&
				RelReclaimCtl->drain_spc_oid == drain_spc)
				RelReclaimCtl->drain_spc_oid = InvalidOid;
			if (scan_status == RELRECLAIM_SCAN_ERROR)
			{
				if (RelReclaimCtl->drain_all_waiters == 0)
					RelReclaimCtl->drain_all = false;
				if (RelReclaimCtl->drain_spc_oid == drain_spc)
					RelReclaimCtl->drain_spc_oid = InvalidOid;
			}

			/*
			 * If a new single-tablespace drain arrived mid-pass (even if an
			 * unrelated tablespace hit a filesystem error), immediately loop
			 * back to service it rather than sleeping for the error backoff.
			 */
			if (OidIsValid(RelReclaimCtl->drain_spc_oid) &&
				RelReclaimCtl->drain_spc_oid != drain_spc)
				preempted_for_other_spc = true;
			SpinLockRelease(&RelReclaimCtl->mutex);

			if (preempted_for_other_spc)
				should_continue = true;
		}

		relreclaim_release_reclaiming_lock();
		ConditionVariableBroadcast(&RelReclaimCtl->drain_cv);

		if (should_exit)
			break;

		/*
		 * Only loop immediately when real work succeeded or new work arrived;
		 * back off on persistent filesystem errors to avoid tight retry
		 * loops.
		 */
		if (should_continue || scan_status == RELRECLAIM_SCAN_WORK)
			continue;

		(void) WaitLatch(MyLatch,
						 WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
						 1000L,
						 WAIT_EVENT_REL_RECLAIMER_MAIN);
	}

	proc_exit(0);
}

static RelReclaimScanStatus
relreclaim_drain_inline(Oid spcOid, uint64 cur_startup_id, int32 my_active)
{
	RelReclaimScanStatus drain_status = RELRECLAIM_SCAN_EMPTY;

	if (!relreclaim_exit_hook_registered)
	{
		before_shmem_exit(relreclaim_producer_onexit, (Datum) 0);
		relreclaim_exit_hook_registered = true;
	}

	ConditionVariableCancelSleep();
	if (!relreclaim_acquire_reclaiming_lock())
		return RELRECLAIM_SCAN_EMPTY;

	ConditionVariableCancelSleep();
	PG_TRY();
	{
		bool		producers_idle;
		uint64		safe_staging_max_batch;

		relreclaim_seed_recovered_stats(cur_startup_id);

		SpinLockAcquire(&RelReclaimCtl->mutex);
		if (!OidIsValid(spcOid))
			RelReclaimCtl->work_pending = false;
		producers_idle = (RelReclaimCtl->active_producers <= my_active);
		safe_staging_max_batch = (producers_idle &&
								  RelReclaimCtl->next_batch_id > 1) ?
			(RelReclaimCtl->next_batch_id - 1) : 0;
		SpinLockRelease(&RelReclaimCtl->mutex);

		drain_status = relreclaim_scan_all_tmpdirs(cur_startup_id,
												   safe_staging_max_batch,
												   true, spcOid, false);

		SpinLockAcquire(&RelReclaimCtl->mutex);
		if (drain_status != RELRECLAIM_SCAN_ERROR &&
			!OidIsValid(spcOid) &&
			!RelReclaimCtl->work_pending &&
			RelReclaimCtl->active_producers <= my_active)
		{
			RelReclaimCtl->pending_files = 0;
			RelReclaimCtl->pending_bytes = 0;
			if (!defer_relation_unlink)
				pg_atomic_write_u32(&RelReclaimCtl->worker_needed, 0);
		}
		SpinLockRelease(&RelReclaimCtl->mutex);
	}
	PG_FINALLY();
	{
		relreclaim_release_reclaiming_lock();
	}
	PG_END_TRY();

	return drain_status;
}

static void
relreclaim_drain_internal(Oid spcOid, bool is_redo)
{
	uint64		cur_startup_id;
	int			no_worker_waits = 0;
	bool		woke_worker = false;
	uint64		wake_pass_gen = 0;
	uint64		wake_spc_pass_gen = 0;
	bool		registered_drain_all = false;
	Oid			registered_drain_spc = InvalidOid;

	if (RelReclaimCtl == NULL)
		return;

	SpinLockAcquire(&RelReclaimCtl->mutex);
	cur_startup_id = RelReclaimCtl->startup_id;
	SpinLockRelease(&RelReclaimCtl->mutex);

	PG_TRY();
	{
		for (;;)
		{
			pid_t		wpid;
			bool		reclaiming;
			Oid			reclaiming_spc;
			bool		target_busy;
			bool		producers_idle;
			uint64		safe_staging_max_batch;
			uint64		cur_pass_gen;
			bool		last_pass_error;
			uint64		cur_spc_pass_gen;
			Oid			last_spc_pass_oid;
			bool		last_spc_pass_error;
			bool		our_pass_failed;
			int32		my_active = relreclaim_producer_registered ? 1 : 0;
			RelReclaimScanStatus check_status;

			relreclaim_check_interrupts();

			SpinLockAcquire(&RelReclaimCtl->mutex);
			reclaiming = RelReclaimCtl->reclaiming;
			reclaiming_spc = RelReclaimCtl->reclaiming_spc_oid;
			producers_idle = (RelReclaimCtl->active_producers <= my_active);
			safe_staging_max_batch = (producers_idle &&
									  RelReclaimCtl->next_batch_id > 1) ?
				(RelReclaimCtl->next_batch_id - 1) : 0;
			cur_pass_gen = RelReclaimCtl->pass_gen;
			last_pass_error = RelReclaimCtl->last_pass_error;
			cur_spc_pass_gen = RelReclaimCtl->spc_pass_gen;
			last_spc_pass_oid = RelReclaimCtl->last_spc_pass_oid;
			last_spc_pass_error = RelReclaimCtl->last_spc_pass_error;
			SpinLockRelease(&RelReclaimCtl->mutex);

			check_status = relreclaim_scan_all_tmpdirs(cur_startup_id,
													   safe_staging_max_batch,
													   false, spcOid, true);
			if (check_status == RELRECLAIM_SCAN_ERROR)
			{
				ConditionVariableCancelSleep();
				if (is_redo)
				{
					ereport(LOG,
							(errcode_for_file_access(),
							 errmsg("could not verify deferred relation reclamation state")));
					break;
				}
				ereport(ERROR,
						(errcode_for_file_access(),
						 errmsg("could not verify deferred relation reclamation state")));
			}

			/*
			 * For a single-tablespace drain (DROP TABLESPACE / tblspc_redo),
			 * only wait on the reclaimer if it is actively scanning that
			 * tablespace; an unrelated tablespace's paced backlog must
			 * neither block DROP TABLESPACE nor lose its pacing.
			 */
			target_busy = OidIsValid(spcOid) ?
				(reclaiming && reclaiming_spc == spcOid) : reclaiming;

			if (check_status == RELRECLAIM_SCAN_EMPTY && !target_busy &&
				producers_idle)
				break;

			/*
			 * If the background reclaimer already ran an urgent pass for our
			 * scope after our wakeup and hit a persistent filesystem error
			 * while matching batches still remain, stop waiting instead of
			 * waking it out of its backoff sleep in a tight loop.  Single-
			 * tablespace drains check only errors recorded for their own
			 * spcOid so an error in an unrelated tablespace never aborts a
			 * healthy DROP TABLESPACE.
			 */
			if (OidIsValid(spcOid))
				our_pass_failed = (cur_spc_pass_gen > wake_spc_pass_gen &&
								   last_spc_pass_oid == spcOid &&
								   last_spc_pass_error);
			else
				our_pass_failed = (cur_pass_gen > wake_pass_gen &&
								   last_pass_error);

			if (woke_worker && !target_busy && our_pass_failed &&
				check_status == RELRECLAIM_SCAN_WORK)
			{
				ConditionVariableCancelSleep();
				if (is_redo)
				{
					ereport(LOG,
							(errmsg("could not drain deferred relation reclamation batches in tablespace %u",
									spcOid)));
					break;
				}
				ereport(ERROR,
						(errcode_for_file_access(),
						 errmsg("could not reclaim deferred relation segments")));
			}

			SpinLockAcquire(&RelReclaimCtl->mutex);
			if (OidIsValid(spcOid))
			{
				/*
				 * Only raise urgency when matching batches or in-flight work
				 * actually exist for this tablespace.
				 */
				if (check_status == RELRECLAIM_SCAN_WORK || target_busy)
				{
					if (OidIsValid(RelReclaimCtl->drain_spc_oid) &&
						RelReclaimCtl->drain_spc_oid != spcOid)
					{
						if (!registered_drain_all)
						{
							RelReclaimCtl->drain_all_waiters++;
							registered_drain_all = true;
						}
						RelReclaimCtl->drain_all = true;
					}
					else
					{
						RelReclaimCtl->drain_spc_oid = spcOid;
						registered_drain_spc = spcOid;
					}
				}
			}
			else if (check_status == RELRECLAIM_SCAN_WORK || target_busy)
			{
				if (!registered_drain_all)
				{
					RelReclaimCtl->drain_all_waiters++;
					registered_drain_all = true;
				}
				RelReclaimCtl->drain_all = true;
			}
			wpid = RelReclaimCtl->worker_pid;
			cur_pass_gen = RelReclaimCtl->pass_gen;
			last_pass_error = RelReclaimCtl->last_pass_error;
			cur_spc_pass_gen = RelReclaimCtl->spc_pass_gen;
			last_spc_pass_oid = RelReclaimCtl->last_spc_pass_oid;
			last_spc_pass_error = RelReclaimCtl->last_spc_pass_error;
			SpinLockRelease(&RelReclaimCtl->mutex);

			if (wpid == 0)
			{
				woke_worker = false;
				if (check_status == RELRECLAIM_SCAN_WORK)
				{
					no_worker_waits++;
					if (no_worker_waits >= 3)
					{
						RelReclaimScanStatus drain_status;

						/*
						 * Worker not running (e.g., disabled or early
						 * recovery); acquire exclusive reclaiming ownership
						 * and drain inline so callers never race or deadlock.
						 */
						drain_status = relreclaim_drain_inline(spcOid,
															   cur_startup_id,
															   my_active);
						if (drain_status == RELRECLAIM_SCAN_ERROR)
						{
							if (is_redo)
							{
								ereport(LOG,
										(errmsg("could not reclaim deferred relation segments in tablespace %u",
												spcOid)));
								break;
							}
							ereport(ERROR,
									(errcode_for_file_access(),
									 errmsg("could not reclaim deferred relation segments")));
						}
						no_worker_waits = 0;
						continue;
					}
				}
			}
			else if (check_status == RELRECLAIM_SCAN_WORK || target_busy)
			{
				bool		pass_completed_ok;

				no_worker_waits = 0;
				if (OidIsValid(spcOid))
					pass_completed_ok = (cur_spc_pass_gen > wake_spc_pass_gen &&
										 !(last_spc_pass_oid == spcOid &&
										   last_spc_pass_error));
				else
					pass_completed_ok = (cur_pass_gen > wake_pass_gen &&
										 !last_pass_error);

				if (!woke_worker || pass_completed_ok)
				{
					wake_pass_gen = cur_pass_gen;
					wake_spc_pass_gen = cur_spc_pass_gen;
					woke_worker = true;
					relreclaim_wakeup_worker(false);
				}
			}
			else
			{
				/*
				 * Nothing ready to reclaim right now; we are only waiting for
				 * active_producers to finish and broadcast drain_cv.  Do not
				 * wake the worker repeatedly in a ping-pong loop.
				 */
				no_worker_waits = 0;
			}

			ConditionVariableTimedSleep(&RelReclaimCtl->drain_cv, 100,
										WAIT_EVENT_REL_RECLAIMER_DRAIN);
		}
	}
	PG_FINALLY();
	{
		ConditionVariableCancelSleep();

		if (registered_drain_all || OidIsValid(registered_drain_spc))
		{
			SpinLockAcquire(&RelReclaimCtl->mutex);
			if (registered_drain_all)
			{
				if (RelReclaimCtl->drain_all_waiters > 0)
					RelReclaimCtl->drain_all_waiters--;
				if (RelReclaimCtl->drain_all_waiters == 0)
					RelReclaimCtl->drain_all = false;
			}
			if (OidIsValid(registered_drain_spc) &&
				RelReclaimCtl->drain_spc_oid == registered_drain_spc)
				RelReclaimCtl->drain_spc_oid = InvalidOid;
			SpinLockRelease(&RelReclaimCtl->mutex);
		}
	}
	PG_END_TRY();
}

void
RelReclaimNoteStartupWorkFound(void)
{
	if (RelReclaimCtl != NULL)
		pg_atomic_write_u32(&RelReclaimCtl->worker_needed, 1);
	else
		relreclaim_startup_found_pending = true;
}

static bool
relreclaim_tmpdir_has_pending_prefix(const char *ts_tmpdir)
{
	DIR		   *dir;
	struct dirent *de;
	size_t		pfx_len = strlen(PG_RELRECLAIM_DIR_PREFIX);
	bool		found = false;

	dir = AllocateDir(ts_tmpdir);
	if (dir == NULL)
		return false;

	while ((de = ReadDirExtended(dir, ts_tmpdir, LOG)) != NULL)
	{
		if (strncmp(de->d_name, PG_RELRECLAIM_DIR_PREFIX, pfx_len) == 0)
		{
			found = true;
			break;
		}
	}

	FreeDir(dir);
	return found;
}

/*
 * Read-only postmaster startup check used when remove_temp_files_after_crash
 * is off so pending pgsql_tmpdrop.* batches still trigger the background
 * reclaimer even if defer_relation_unlink is disabled.
 */
void
RelReclaimScanForPendingAtStartup(void)
{
	char		ts_tmpdir[MAXPGPATH];
	DIR		   *spc_dir;
	struct dirent *spc_de;

	if (relreclaim_build_ts_tmpdir(DEFAULTTABLESPACE_OID, ts_tmpdir,
								   sizeof(ts_tmpdir)) &&
		relreclaim_tmpdir_has_pending_prefix(ts_tmpdir))
	{
		RelReclaimNoteStartupWorkFound();
		return;
	}

	spc_dir = AllocateDir(PG_TBLSPC_DIR);
	if (spc_dir == NULL)
		return;

	while ((spc_de = ReadDirExtended(spc_dir, PG_TBLSPC_DIR, LOG)) != NULL)
	{
		int			n;

		if (strcmp(spc_de->d_name, ".") == 0 ||
			strcmp(spc_de->d_name, "..") == 0)
			continue;

		n = snprintf(ts_tmpdir, sizeof(ts_tmpdir), "%s/%s/%s/%s",
					 PG_TBLSPC_DIR, spc_de->d_name,
					 TABLESPACE_VERSION_DIRECTORY, PG_TEMP_FILES_DIR);
		if (n < 0 || (size_t) n >= sizeof(ts_tmpdir))
			continue;

		if (relreclaim_tmpdir_has_pending_prefix(ts_tmpdir))
		{
			RelReclaimNoteStartupWorkFound();
			break;
		}
	}

	FreeDir(spc_dir);
}

/*
 * Lock-free check called by the postmaster main loop.  Never acquires any
 * shared-memory spinlock so a crashed child cannot wedge the postmaster.
 */
bool
RelReclaimHasPendingWork(void)
{
	if (RelReclaimCtl == NULL)
		return relreclaim_startup_found_pending;

	return (pg_atomic_read_u32(&RelReclaimCtl->worker_needed) != 0);
}

void
RelReclaimDrainTablespace(Oid spcOid, bool isRedo)
{
	relreclaim_drain_internal(spcOid, isRedo);
}

/*
 * Best-effort emergency drain called when relation extension hits ENOSPC.
 * Returns true if deferred relation bytes or files were reclaimed in spcOid
 * (so the caller should retry once), or false if nothing was pending or
 * draining is unsafe in the current execution context.
 */
bool
RelReclaimTryFreeSpace(Oid spcOid)
{
	int64		bytes_before;
	int64		files_before;
	int64		bytes_after;
	int64		files_after;

	if (RelReclaimCtl == NULL || CritSectionCount > 0 ||
		(!defer_relation_unlink && !RelReclaimHasPendingWork()))
		return false;

	SpinLockAcquire(&RelReclaimCtl->mutex);
	bytes_before = RelReclaimCtl->reclaimed_bytes;
	files_before = RelReclaimCtl->reclaimed_files;
	SpinLockRelease(&RelReclaimCtl->mutex);

	relreclaim_drain_internal(spcOid, true);

	SpinLockAcquire(&RelReclaimCtl->mutex);
	bytes_after = RelReclaimCtl->reclaimed_bytes;
	files_after = RelReclaimCtl->reclaimed_files;
	SpinLockRelease(&RelReclaimCtl->mutex);

	return (bytes_after > bytes_before || files_after > files_before);
}

void
RelReclaimDrainAll(void)
{
	relreclaim_drain_internal(InvalidOid, false);
}

/*
 * SQL function: pg_get_relation_reclaim_state()
 */
Datum
pg_get_relation_reclaim_state(PG_FUNCTION_ARGS)
{
#define PG_GET_RELRECLAIM_STATE_COLS 10
	TupleDesc	tupdesc;
	Datum		values[PG_GET_RELRECLAIM_STATE_COLS] = {0};
	bool		nulls[PG_GET_RELRECLAIM_STATE_COLS] = {0};
	RelReclaimCtlData snap;

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");

	memset(&snap, 0, sizeof(snap));
	if (RelReclaimCtl != NULL)
	{
		SpinLockAcquire(&RelReclaimCtl->mutex);
		snap.worker_pid = RelReclaimCtl->worker_pid;
		snap.pending_files = RelReclaimCtl->pending_files;
		snap.pending_bytes = RelReclaimCtl->pending_bytes;
		snap.reclaimed_files = RelReclaimCtl->reclaimed_files;
		snap.reclaimed_bytes = RelReclaimCtl->reclaimed_bytes;
		snap.batches_enqueued = RelReclaimCtl->batches_enqueued;
		snap.batches_completed = RelReclaimCtl->batches_completed;
		snap.trunc_time_us = RelReclaimCtl->trunc_time_us;
		snap.unlink_time_us = RelReclaimCtl->unlink_time_us;
		snap.sync_fallback_files = RelReclaimCtl->sync_fallback_files;
		SpinLockRelease(&RelReclaimCtl->mutex);
	}

	if (snap.worker_pid != 0)
		values[0] = Int32GetDatum((int32) snap.worker_pid);
	else
		nulls[0] = true;

	values[1] = Int64GetDatum(snap.pending_files);
	values[2] = Int64GetDatum(snap.pending_bytes);
	values[3] = Int64GetDatum(snap.reclaimed_files);
	values[4] = Int64GetDatum(snap.reclaimed_bytes);
	values[5] = Int64GetDatum(snap.batches_enqueued);
	values[6] = Int64GetDatum(snap.batches_completed);
	values[7] = Float8GetDatum((double) snap.trunc_time_us / 1000.0);
	values[8] = Float8GetDatum((double) snap.unlink_time_us / 1000.0);
	values[9] = Int64GetDatum(snap.sync_fallback_files);

	PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}

/*
 * SQL function: pg_wait_for_relation_reclamation()
 */
Datum
pg_wait_for_relation_reclamation(PG_FUNCTION_ARGS)
{
#ifdef WIN32
	/*
	 * Ask all backends to drop dangling smgr descriptors before draining so
	 * batch rmdir() on Windows does not see STATUS_DELETE_PENDING handles.
	 */
	WaitForProcSignalBarrier(EmitProcSignalBarrier(PROCSIGNAL_BARRIER_SMGRRELEASE));
#endif
	RelReclaimDrainAll();
	PG_RETURN_VOID();
}
