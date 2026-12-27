# Copyright (c) 2026, PostgreSQL Global Development Group

# Test asynchronous background relation segment reclamation (defer_relation_unlink)
# across primary, physical standby, privileges, SIGHUP chunk_size=0 reload,
# pg_basebackup/pg_verifybackup, DROP TABLESPACE, ENOSPC emergency drain,
# crash recovery, and dynamic enable/disable.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

# Helper to count pgsql_tmpdrop.* directories in a pgsql_tmp directory.
sub count_tmpdrop_dirs
{
	my ($tmpdir) = @_;
	return 0 unless -d $tmpdir;
	opendir(my $dh, $tmpdir) or die "cannot open $tmpdir: $!";
	my @entries = grep { /^pgsql_tmpdrop\./ } readdir($dh);
	closedir($dh);
	return scalar(@entries);
}

# Start primary with defer_relation_unlink = off (the default).
my $primary = PostgreSQL::Test::Cluster->new('primary');
$primary->init(allows_streaming => 1);
$primary->append_conf(
	'postgresql.conf', q{
defer_relation_unlink = off
defer_relation_unlink_min_size = 0
log_min_messages = 'warning, relreclaim:debug1'
});
$primary->start;

# Verify default-off: no relation reclaimer auxiliary process is spawned even
# after dropping relations.
for my $i (1 .. 3)
{
	$primary->safe_psql('postgres',
		"CREATE TABLE relreclaim_off_$i (id int); INSERT INTO relreclaim_off_$i VALUES (1); DROP TABLE relreclaim_off_$i;"
	);
}
$primary->safe_psql('postgres', 'SELECT 1;');

my $worker_count = $primary->safe_psql('postgres',
	"SELECT count(*) FROM pg_stat_activity WHERE backend_type = 'relation reclaimer';"
);
is($worker_count, '0',
	'no relation reclaimer process runs when defer_relation_unlink is off');

my $log_off = slurp_file($primary->logfile);
my $starts_off = () = ($log_off =~ /relation reclaimer started/g);
is($starts_off, 0,
	'drops with defer_relation_unlink = off never fork relation reclaimer');

my $stat_off = $primary->safe_psql('postgres',
	"SELECT worker_pid IS NULL, batches_enqueued FROM pg_get_relation_reclaim_state();"
);
is($stat_off, 't|0',
	'pg_get_relation_reclaim_state reports NULL worker_pid and 0 batches when disabled'
);

# Verify privilege restrictions: non-superusers cannot invoke either function by default.
$primary->safe_psql('postgres', 'CREATE ROLE relreclaim_lowpriv LOGIN;');
my ($rc_wait, $out_wait, $err_wait) = $primary->psql(
	'postgres',
	'SET ROLE relreclaim_lowpriv; SELECT pg_wait_for_relation_reclamation();'
);
isnt($rc_wait, 0,
	'non-superuser cannot call pg_wait_for_relation_reclamation()');
like($err_wait, qr/permission denied for function pg_wait_for_relation_reclamation/,
	'permission denied error for pg_wait_for_relation_reclamation()');

my ($rc_state, $out_state, $err_state) = $primary->psql(
	'postgres',
	'SET ROLE relreclaim_lowpriv; SELECT * FROM pg_get_relation_reclaim_state();'
);
isnt($rc_state, 0,
	'non-superuser cannot call pg_get_relation_reclaim_state() by default');
like($err_state, qr/permission denied for function pg_get_relation_reclaim_state/,
	'permission denied error for pg_get_relation_reclaim_state()');

# Set up a physical streaming standby.
my $backup_name = 'initial_backup';
$primary->backup($backup_name);

my $standby = PostgreSQL::Test::Cluster->new('standby');
$standby->init_from_backup($primary, $backup_name, has_streaming => 1);
$standby->append_conf(
	'postgresql.conf', q{
defer_relation_unlink = on
defer_relation_unlink_min_size = 0
defer_relation_unlink_chunk_size = 1MB
defer_relation_unlink_duty_pct = 100
});
$standby->start;

# Enable defer_relation_unlink dynamically via SIGHUP on primary.
$primary->append_conf(
	'postgresql.conf', q{
defer_relation_unlink = on
defer_relation_unlink_min_size = 0
defer_relation_unlink_chunk_size = 1MB
defer_relation_unlink_duty_pct = 100
});
$primary->reload;

# Relation reclaimer should launch and appear in pg_stat_activity on both nodes.
$primary->poll_query_until('postgres',
	"SELECT count(*) = 1 FROM pg_stat_activity WHERE backend_type = 'relation reclaimer';"
) or die "relation reclaimer did not start on primary";

$standby->poll_query_until('postgres',
	"SELECT count(*) = 1 FROM pg_stat_activity WHERE backend_type = 'relation reclaimer';"
) or die "relation reclaimer did not start on standby";

pass('relation reclaimer starts dynamically on primary and runs on standby');

# Create a table with an index (non-MAIN forks + standby seg0 are detached)
# and verify deferred reclamation on both primary and standby.
$primary->safe_psql(
	'postgres', q{
CREATE TABLE relreclaim_t1 (id int, pad text);
INSERT INTO relreclaim_t1
  SELECT g, repeat('x', 400) FROM generate_series(1, 5000) g;
CREATE INDEX relreclaim_t1_idx ON relreclaim_t1 (id);
VACUUM relreclaim_t1;
CHECKPOINT;
});
$primary->wait_for_replay_catchup($standby);

$primary->safe_psql('postgres', 'DROP TABLE relreclaim_t1;');
$primary->wait_for_replay_catchup($standby);

$primary->safe_psql('postgres', 'SELECT pg_wait_for_relation_reclamation();');
$standby->safe_psql('postgres', 'SELECT pg_wait_for_relation_reclamation();');

my ($p_enq, $p_done, $p_rec, $p_pend) = split /\|/,
  $primary->safe_psql('postgres',
	"SELECT batches_enqueued, batches_completed, reclaimed_files, pending_files FROM pg_get_relation_reclaim_state();"
  );
cmp_ok($p_enq, '>', 0, 'primary enqueued deferred reclaim batch');
is($p_done, $p_enq, 'primary completed all enqueued batches');
cmp_ok($p_rec, '>', 0, 'primary reclaimed detached relation files');
is($p_pend, '0', 'primary pending_files drained to 0');

my ($s_enq, $s_done, $s_rec, $s_pend) = split /\|/,
  $standby->safe_psql('postgres',
	"SELECT batches_enqueued, batches_completed, reclaimed_files, pending_files FROM pg_get_relation_reclaim_state();"
  );
cmp_ok($s_enq, '>', 0, 'standby enqueued deferred reclaim batch (including seg0)');
is($s_done, $s_enq, 'standby completed all enqueued batches');
cmp_ok($s_rec, '>', 0, 'standby reclaimed detached relation files');
is($s_pend, '0', 'standby pending_files drained to 0');

is(count_tmpdrop_dirs($primary->data_dir . '/base/pgsql_tmp'),
	0, 'no leftover pgsql_tmpdrop dirs on primary after drain');
is(count_tmpdrop_dirs($standby->data_dir . '/base/pgsql_tmp'),
	0, 'no leftover pgsql_tmpdrop dirs on standby after drain');

# Test DROP TABLESPACE coordination on both primary and standby.
$primary->safe_psql(
	'postgres', q{
SET allow_in_place_tablespaces = true;
CREATE TABLESPACE ts_reclaim LOCATION '';
CREATE TABLE ts_tab (id int, pad text) TABLESPACE ts_reclaim;
INSERT INTO ts_tab SELECT g, repeat('y', 400) FROM generate_series(1, 2000) g;
VACUUM ts_tab;
CHECKPOINT;
DROP TABLE ts_tab;
CHECKPOINT;
DROP TABLESPACE ts_reclaim;
});
$primary->wait_for_replay_catchup($standby);
pass('DROP TABLESPACE drained deferred batches on primary and standby');

# Regression test: reloading defer_relation_unlink_chunk_size = 0 mid-reclaim
# must finish truncating to 0 rather than looping forever.
$primary->append_conf(
	'postgresql.conf', q{
defer_relation_unlink_chunk_size = 64kB
defer_relation_unlink_duty_pct = 5
});
$primary->reload;

$primary->safe_psql(
	'postgres', q{
CREATE TABLE relreclaim_chunk (id int, pad text);
INSERT INTO relreclaim_chunk
  SELECT g, repeat('c', 500) FROM generate_series(1, 6000) g;
CREATE INDEX relreclaim_chunk_idx ON relreclaim_chunk (id);
VACUUM relreclaim_chunk;
CHECKPOINT;
DROP TABLE relreclaim_chunk;
});

$primary->append_conf(
	'postgresql.conf', q{
defer_relation_unlink_chunk_size = 0
defer_relation_unlink_duty_pct = 100
});
$primary->reload;

$primary->safe_psql('postgres', 'SELECT pg_wait_for_relation_reclamation();');
is(count_tmpdrop_dirs($primary->data_dir . '/base/pgsql_tmp'),
	0, 'reloading chunk_size = 0 completes reclamation without looping');

# Restore fast pacing for remaining tests.
$primary->append_conf(
	'postgresql.conf', q{
defer_relation_unlink_chunk_size = 1MB
defer_relation_unlink_duty_pct = 100
});
$primary->reload;

# Deterministic injection-point tests (pg_basebackup/pg_verifybackup while
# batches are pending, immediate crash recovery with counter seeding,
# disabled restart draining, and ENOSPC emergency drain on extend).
if ($ENV{enable_injection_points} eq 'yes')
{
	$primary->safe_psql('postgres', 'CREATE EXTENSION injection_points;');
	$primary->safe_psql('postgres',
		"SELECT injection_points_attach('relreclaim-before-reclaim', 'wait');"
	);

	$primary->safe_psql(
		'postgres', q{
CREATE TABLE relreclaim_paused (id int, pad text);
INSERT INTO relreclaim_paused
  SELECT g, repeat('z', 400) FROM generate_series(1, 3000) g;
VACUUM relreclaim_paused;
CHECKPOINT;
DROP TABLE relreclaim_paused;
});

	# Wait deterministically until relation reclaimer hits the injection point.
	$primary->wait_for_event('relation reclaimer',
		'relreclaim-before-reclaim');

	cmp_ok(count_tmpdrop_dirs($primary->data_dir . '/base/pgsql_tmp'),
		'>', 0, 'detached batch directory is present in pgsql_tmp while paused');

	# pg_basebackup + pg_verifybackup must succeed while pending batches exist.
	my $bdir = PostgreSQL::Test::Utils::tempdir . '/backup_while_pending';
	$primary->command_ok(
		[
			'pg_basebackup', '-D', $bdir, '-h', $primary->host, '-p',
			$primary->port, '--checkpoint=fast', '--no-sync'
		],
		'pg_basebackup succeeds while deferred reclaim batches are pending');
	$primary->command_ok(
		[ 'pg_verifybackup', $bdir ],
		'pg_verifybackup passes on backup taken while reclaim batches were pending'
	);

	# Immediate crash while batches remain paused in base/pgsql_tmp/.
	$primary->stop('immediate');
	cmp_ok(count_tmpdrop_dirs($primary->data_dir . '/base/pgsql_tmp'),
		'>', 0, 'pending batch directory survives immediate crash');

	# Restart with defer_relation_unlink = on: startup skips pgsql_tmpdrop.*
	# and the relation reclaimer seeds pending counters and drains it
	# asynchronously.
	$primary->start;
	$primary->safe_psql('postgres',
		'SELECT pg_wait_for_relation_reclamation();');
	is(count_tmpdrop_dirs($primary->data_dir . '/base/pgsql_tmp'),
		0, 'pending batch directory reclaimed after crash recovery');

	my ($c_enq, $c_done, $c_rec, $c_bytes, $c_pend) = split /\|/,
	  $primary->safe_psql('postgres',
		"SELECT batches_enqueued, batches_completed, reclaimed_files, reclaimed_bytes, pending_files FROM pg_get_relation_reclaim_state();"
	  );
	cmp_ok($c_enq, '>', 0,
		'crash-recovered batch counted in batches_enqueued');
	is($c_done, $c_enq,
		'crash-recovered batches_completed matches batches_enqueued');
	cmp_ok($c_rec, '>', 0,
		'crash-recovered files counted in reclaimed_files');
	cmp_ok($c_bytes, '>', 0,
		'crash-recovered bytes counted in reclaimed_bytes');
	is($c_pend, '0', 'crash-recovered pending_files drained to 0');

	# Restart with defer_relation_unlink = off while a batch is still on disk:
	# startup must NOT delete it synchronously; instead the reclaimer starts,
	# drains the batch asynchronously, and exits once empty.
	$primary->safe_psql('postgres',
		"SELECT injection_points_attach('relreclaim-before-reclaim', 'wait');"
	);
	$primary->safe_psql(
		'postgres', q{
CREATE TABLE relreclaim_off_restart (id int, pad text);
INSERT INTO relreclaim_off_restart
  SELECT g, repeat('q', 400) FROM generate_series(1, 3000) g;
VACUUM relreclaim_off_restart;
CHECKPOINT;
DROP TABLE relreclaim_off_restart;
});
	$primary->wait_for_event('relation reclaimer',
		'relreclaim-before-reclaim');
	$primary->stop('immediate');
	cmp_ok(count_tmpdrop_dirs($primary->data_dir . '/base/pgsql_tmp'),
		'>', 0, 'batch survives crash before disabled restart');

	$primary->append_conf('postgresql.conf', "\ndefer_relation_unlink = off\n");
	$primary->start;
	$primary->safe_psql('postgres',
		'SELECT pg_wait_for_relation_reclamation();');
	is(count_tmpdrop_dirs($primary->data_dir . '/base/pgsql_tmp'),
		0, 'disabled restart drained leftover batch asynchronously');

	$primary->poll_query_until('postgres',
		"SELECT count(*) = 0 FROM pg_stat_activity WHERE backend_type = 'relation reclaimer';"
	) or die "relation reclaimer did not exit after draining leftover batch while disabled";
	pass('relation reclaimer exits after draining leftover batch on disabled restart');

	# Re-enable so the ENOSPC recovery and SIGHUP disable tests run with the
	# reclaimer active.
	$primary->append_conf('postgresql.conf', "\ndefer_relation_unlink = on\n");
	$primary->reload;
	$primary->poll_query_until('postgres',
		"SELECT count(*) = 1 FROM pg_stat_activity WHERE backend_type = 'relation reclaimer';"
	) or die "relation reclaimer did not relaunch on reload-on";

	# Verify ENOSPC emergency drain on relation extension:
	# 1. With a paced backlog pending in base/pgsql_tmp, simulated ENOSPC in
	#    mdzeroextend() drains the tablespace urgently and retries once so the
	#    INSERT succeeds.
	$primary->append_conf(
		'postgresql.conf', q{
defer_relation_unlink_chunk_size = 8kB
defer_relation_unlink_duty_pct = 1
});
	$primary->reload;

	$primary->safe_psql('postgres',
		'CREATE TABLE relreclaim_enospc_ok (id int, pad text);'
		  . 'CREATE TABLE relreclaim_enospc_fail (id int, pad text);');

	my $enospc_batch =
	  $primary->data_dir . '/base/pgsql_tmp/pgsql_tmpdrop.1.99';
	mkdir($enospc_batch) or die "mkdir $enospc_batch: $!";
	open(my $efh, '>', "$enospc_batch/1")
	  or die "open $enospc_batch/1: $!";
	binmode($efh);
	print $efh ('e' x (1024 * 1024)) for 1 .. 32;
	close($efh) or die "close $enospc_batch/1: $!";

	$primary->safe_psql('postgres',
		"SELECT injection_points_attach('relreclaim-mdzeroextend-enospc', 'notice');"
	);
	my ($rc_enospc_ok, $out_enospc_ok, $err_enospc_ok) = $primary->psql(
		'postgres',
		"INSERT INTO relreclaim_enospc_ok VALUES (1, 'ok');"
	);
	is($rc_enospc_ok, 0,
		'relation extension recovers from ENOSPC after urgent deferred reclamation'
	);
	is(count_tmpdrop_dirs($primary->data_dir . '/base/pgsql_tmp'),
		0, 'ENOSPC emergency drain emptied pending batch in default tablespace'
	);

	# 2. With no pending batches left, simulated ENOSPC must propagate the
	#    genuine disk-full error rather than masking it.
	my ($rc_enospc_fail, $out_enospc_fail, $err_enospc_fail) = $primary->psql(
		'postgres',
		"INSERT INTO relreclaim_enospc_fail VALUES (1, 'fail');"
	);
	$primary->safe_psql('postgres',
		"SELECT injection_points_detach('relreclaim-mdzeroextend-enospc');"
	);
	isnt($rc_enospc_fail, 0,
		'relation extension fails on ENOSPC when no deferred batches exist');
	like($err_enospc_fail, qr/could not extend file/,
		'genuine ENOSPC error propagates when nothing could be reclaimed');

	$primary->append_conf(
		'postgresql.conf', q{
defer_relation_unlink_chunk_size = 1MB
defer_relation_unlink_duty_pct = 100
});
	$primary->reload;
}

# Disable defer_relation_unlink dynamically via SIGHUP: worker should exit.
$primary->append_conf('postgresql.conf', "\ndefer_relation_unlink = off\n");
$primary->reload;

$primary->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_activity WHERE backend_type = 'relation reclaimer';"
) or die "relation reclaimer did not exit after disabling defer_relation_unlink";

pass('relation reclaimer exits after defer_relation_unlink = off reload');

# Verify filesystem error handling (skip on Windows or when running as root).
if (!$windows_os && $> != 0)
{
	# 1. Inline drain (worker off) must propagate scan errors instead of
	# returning success while leaving the stuck batch behind.
	my $stuck_dir = $primary->data_dir . '/base/pgsql_tmp/pgsql_tmpdrop.1.1';
	mkdir($stuck_dir) or die "mkdir $stuck_dir: $!";
	append_to_file("$stuck_dir/1", 'x' x 8192);
	chmod(0500, $stuck_dir) or die "chmod $stuck_dir: $!";

	my ($rc_inline, $out_inline, $err_inline) =
	  $primary->psql('postgres', 'SELECT pg_wait_for_relation_reclamation();');
	isnt($rc_inline, 0,
		'inline drain reports error on unreadable/unmodifiable batch dir');
	like($err_inline, qr/could not reclaim deferred relation segments/,
		'inline drain reports reclamation error');

	# 2. Worker-assisted drain must report error without a livelock.
	$primary->append_conf('postgresql.conf', "\ndefer_relation_unlink = on\n");
	$primary->reload;
	$primary->poll_query_until('postgres',
		"SELECT count(*) = 1 FROM pg_stat_activity WHERE backend_type = 'relation reclaimer';"
	) or die "relation reclaimer did not restart for error test";

	my ($rc_bg, $out_bg, $err_bg) =
	  $primary->psql('postgres', 'SELECT pg_wait_for_relation_reclamation();');
	isnt($rc_bg, 0,
		'worker-assisted drain reports error instead of livelocking');
	like($err_bg, qr/could not reclaim deferred relation segments/,
		'worker-assisted drain reports reclamation error');

	# Restoring permissions must allow pg_wait_for_relation_reclamation() to
	# succeed.
	chmod(0700, $stuck_dir) or die "chmod 0700 $stuck_dir: $!";
	$primary->safe_psql('postgres',
		'SELECT pg_wait_for_relation_reclamation();');
	is(count_tmpdrop_dirs($primary->data_dir . '/base/pgsql_tmp'),
		0, 'stuck batch drained once permissions were restored');

	# 2b. A persistent error in base/pgsql_tmp must NOT abort a healthy
	# DROP TABLESPACE on an unrelated tablespace that has its own valid batch.
	$primary->safe_psql(
		'postgres', q{
SET allow_in_place_tablespaces = true;
CREATE TABLESPACE ts_good LOCATION '';
});
	my $ts_good_oid = $primary->safe_psql('postgres',
		"SELECT oid FROM pg_tablespace WHERE spcname = 'ts_good';");
	my @good_ver_dirs = glob($primary->data_dir . "/pg_tblspc/$ts_good_oid/PG_*");
	ok(scalar(@good_ver_dirs) == 1, 'primary created ts_good version directory');

	my $base_err_dir = $primary->data_dir . '/base/pgsql_tmp/pgsql_tmpdrop.1.2';
	mkdir($base_err_dir) or die "mkdir $base_err_dir: $!";
	append_to_file("$base_err_dir/1", 'x' x 8192);
	chmod(0500, $base_err_dir) or die "chmod $base_err_dir: $!";

	my $good_tmpdir = $good_ver_dirs[0] . '/pgsql_tmp';
	mkdir($good_tmpdir) unless -d $good_tmpdir;
	my $good_batch = "$good_tmpdir/pgsql_tmpdrop.1.3";
	mkdir($good_batch) or die "mkdir $good_batch: $!";
	append_to_file("$good_batch/1", 'y' x 8192);

	my ($rc_good, $out_good, $err_good) =
	  $primary->psql('postgres', 'DROP TABLESPACE ts_good;');
	chmod(0700, $base_err_dir);
	is($rc_good, 0,
		'healthy DROP TABLESPACE succeeds despite unrelated error in base/pgsql_tmp'
	);
	$primary->safe_psql('postgres',
		'SELECT pg_wait_for_relation_reclamation();');

	# 3. tblspc_redo() on standby must NOT crash the startup process if the
	# tablespace's pgsql_tmp directory has broken permissions.
	$primary->safe_psql(
		'postgres', q{
SET allow_in_place_tablespaces = true;
CREATE TABLESPACE ts_perm LOCATION '';
});
	my $ts_perm_oid = $primary->safe_psql('postgres',
		"SELECT oid FROM pg_tablespace WHERE spcname = 'ts_perm';");
	$primary->wait_for_replay_catchup($standby);

	my @ver_dirs = glob($standby->data_dir . "/pg_tblspc/$ts_perm_oid/PG_*");
	ok(scalar(@ver_dirs) == 1, 'standby created ts_perm version directory');
	my $bad_tmpdir = $ver_dirs[0] . '/pgsql_tmp';
	mkdir($bad_tmpdir) or die "mkdir $bad_tmpdir: $!";
	chmod(0000, $bad_tmpdir) or die "chmod 0000 $bad_tmpdir: $!";

	$primary->safe_psql(
		'postgres', q{
DROP TABLESPACE ts_perm;
CREATE TABLE after_ts_perm_drop (id int);
INSERT INTO after_ts_perm_drop VALUES (42);
});
	$primary->wait_for_replay_catchup($standby);
	chmod(0700, $bad_tmpdir);

	my $after_val = $standby->safe_psql('postgres',
		'SELECT id FROM after_ts_perm_drop;');
	is($after_val, '42',
		'standby survived tblspc_redo() pgsql_tmp EACCES and kept replaying WAL'
	);
}

# Verify that an unrelated DROP TABLESPACE (including tblspc_redo() on standby)
# does NOT disable pacing or force an urgent drain on another tablespace's
# paced backlog, and that pending_bytes ticks down incrementally per chunk.
$standby->append_conf(
	'postgresql.conf', q{
defer_relation_unlink_chunk_size = 8kB
defer_relation_unlink_duty_pct = 1
});
$standby->reload;

$primary->safe_psql(
	'postgres', q{
CREATE TABLE relreclaim_paced AS
  SELECT g, repeat('p', 400) AS pad FROM generate_series(1, 20000) g;
CHECKPOINT;
});
$primary->wait_for_replay_catchup($standby);

$primary->safe_psql('postgres', 'DROP TABLE relreclaim_paced;');
$primary->wait_for_replay_catchup($standby);

my $pend_before = $standby->safe_psql('postgres',
	'SELECT pending_bytes FROM pg_get_relation_reclaim_state();');
cmp_ok($pend_before, '>', 0,
	'standby has active paced backlog before unrelated DROP TABLESPACE');

$primary->safe_psql(
	'postgres', q{
SET allow_in_place_tablespaces = true;
CREATE TABLESPACE ts_unrelated LOCATION '';
DROP TABLESPACE ts_unrelated;
});
$primary->wait_for_replay_catchup($standby);

my $pend_after = $standby->safe_psql('postgres',
	'SELECT pending_bytes FROM pg_get_relation_reclaim_state();');
cmp_ok($pend_after, '>', 0,
	'unrelated DROP TABLESPACE replay leaves default tablespace paced backlog intact'
);

# Restore fast pacing on standby and verify drain completes.
$standby->append_conf(
	'postgresql.conf', q{
defer_relation_unlink_chunk_size = 1MB
defer_relation_unlink_duty_pct = 100
});
$standby->reload;
$standby->safe_psql('postgres', 'SELECT pg_wait_for_relation_reclamation();');
is(count_tmpdrop_dirs($standby->data_dir . '/base/pgsql_tmp'),
	0, 'standby paced backlog drained after restoring pacing');

$standby->stop;
$primary->stop;
done_testing();
