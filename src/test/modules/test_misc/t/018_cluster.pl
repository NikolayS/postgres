# Copyright (c) 2026, PostgreSQL Global Development Group
#
# Test pg_cluster_query and pg_cluster_exec across databases and sessions.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('node');
$node->init(auth_extra => [ '--create-role' => 'regress_cluster' ]);
$node->append_conf(
	'postgresql.conf', q{
log_statement = 'mod'
max_worker_processes = 1
max_logical_replication_workers = 0
max_parallel_workers = 0
});
$node->start;

my @login = ('--username' => 'regress_cluster');

sub check_error
{
	local $Test::Builder::Level = $Test::Builder::Level + 1;
	my ($sql, $state, $name, @params) = @_;
	my ($ret, $out, $err) = $node->psql(
		'postgres', $sql,
		extra_params => [ '--variable' => 'VERBOSITY=sqlstate', @params ],
		timeout => $PostgreSQL::Test::Utils::timeout_default);
	ok($ret == 3 && $err =~ /ERROR:\s+$state\b/, $name)
	  or diag("expected $state, got exit $ret, stdout '$out', stderr '$err'");
}

$node->safe_psql(
	'postgres', q{
CREATE USER regress_cluster;
CREATE DATABASE target;
CREATE TABLE items (id int);
CREATE INDEX items_idx ON items (id);
});
$node->safe_psql(
	'target', q{
CREATE TABLE items (id int, owner name DEFAULT CURRENT_USER);
INSERT INTO items VALUES (1, DEFAULT), (2, 'regress_cluster');
CREATE INDEX items_idx ON items (id);
ALTER TABLE items ENABLE ROW LEVEL SECURITY;
CREATE POLICY own_rows ON items USING (owner = CURRENT_USER);
});

is( $node->safe_psql(
		'postgres', q{
SELECT * FROM pg_cluster_query('postgres',
    $$SELECT current_setting('lock_timeout')$$) AS t(s text);
SELECT * FROM pg_cluster_query('target',
    $$SELECT current_setting('lock_timeout')$$) AS t(s text)}),
	"30s\n0",
	'default lock timeout bounds self calls only');
my ($ret, $out, $err) = $node->psql(
	'postgres', q{
SELECT * FROM pg_cluster_query('target', 'SELECT 1/0') AS t(i int)});
like(
	$err,
	qr/cluster query worker for database "target"/,
	'worker error context identifies the database');

# Check startup errors before the target can run the command.
$node->safe_psql('postgres', 'ALTER DATABASE target ALLOW_CONNECTIONS false');
check_error(
	q{SELECT * FROM pg_cluster_query('target', 'SELECT 1') AS t(i int)},
	'55000', 'respect a database closed to connections');
$node->safe_psql('postgres', 'ALTER DATABASE target ALLOW_CONNECTIONS true');

# A successful PortalRun does not imply a successful commit.
$node->safe_psql(
	'target', q{
CREATE TABLE parents (id int PRIMARY KEY);
CREATE TABLE children (id int REFERENCES parents DEFERRABLE INITIALLY DEFERRED)}
);
check_error(
	q{SELECT pg_cluster_exec('target', 'INSERT INTO public.children VALUES (1)')},
	'23503',
	'propagate a failure during commit');
is($node->safe_psql('target', 'SELECT count(*) FROM children'),
	'0', 'failed commit left no row');

# Resolve and measure the index in the target, where its OID is meaningful.
my $index = q{
SELECT indexrelid, pg_relation_size(indexrelid), indisvalid
FROM pg_index WHERE indexrelid = 'public.items_idx'::regclass};
my $before = $node->safe_psql('target', $index);
is( $node->safe_psql(
		'postgres', qq{
SELECT * FROM pg_cluster_query('target', \$\$$index\$\$)
  AS t(idx oid, bytes bigint, valid bool)}),
	$before,
	'index size and validity match a direct connection');

is( $node->safe_psql(
		'postgres', q{
SELECT pg_cluster_exec('target', 'REINDEX INDEX CONCURRENTLY public.items_idx',
                       '10s', '1min')}),
	'REINDEX',
	'concurrent reindex in another database');
my ($old_oid) = split /\|/, $before;
my ($new_oid, $size, $valid) = split /\|/, $node->safe_psql('target', $index);
isnt($new_oid, $old_oid, 'concurrent reindex replaced the index');
is($valid, 't', 'replacement index is valid');

is( $node->safe_psql(
		'postgres',
		q{SELECT pg_cluster_exec('target', 'DROP INDEX CONCURRENTLY public.items_idx')}
	),
	'DROP INDEX',
	'drop the target index');
is($node->safe_psql('target', q{SELECT to_regclass('items_idx') IS NULL}),
	't', 'index is gone in target');
check_error(
	q{SELECT pg_cluster_exec('postgres',
	                         'REINDEX INDEX CONCURRENTLY public.items_idx')},
	'0A000', 'reject concurrent maintenance in the calling database');

# Even a call to the same database runs in an independent transaction.
is( $node->safe_psql(
		'postgres', q{
BEGIN;
INSERT INTO items VALUES (1);
SELECT * FROM pg_cluster_query('postgres',
    'SELECT count(*) FROM public.items') AS t(n bigint);
SELECT pg_cluster_exec('postgres', 'INSERT INTO public.items VALUES (2)');
ROLLBACK;
SELECT id FROM items;}),
	"0\nINSERT 0 1\n2",
	'worker cannot see uncommitted rows and commits independently');

# Exercise every alignment of the end of the variable-length request.
is( $node->safe_psql(
		'postgres', q{
SELECT sum(t.n) FROM generate_series(0, 7) i,
 LATERAL pg_cluster_query('postgres', 'SELECT 1' || repeat(' ', i)) AS t(n int)}
	),
	'8',
	'queue alignment does not depend on query length');

# Exercise the queue with a single large value as well as multiple rows.
is( $node->safe_psql(
		'postgres', q{
SELECT count(*), sum(i), bool_and(s = repeat(i::text, 262144)), count(n)
FROM pg_cluster_query('target', $$
    SELECT i, repeat(i::text, 262144), NULL::int FROM generate_series(1,4) i
$$) AS t(i int, s text, n int)}),
	'4|10|t|0',
	'large rows and nulls survive transfer');

check_error(
	q{SELECT * FROM pg_cluster_query('target', 'SELECT 1') AS t(s text)},
	'42804', 'reject a mismatched record type');
check_error(
	q{SELECT * FROM pg_cluster_query('target', 'SELECT 1/0') AS t(i int)},
	'22012', 'propagate worker SQLSTATE');
check_error(
	q{SELECT * FROM pg_cluster_query('target', $$
	    WITH d AS (DELETE FROM public.items RETURNING id) SELECT id FROM d
	$$) AS t(i int)},
	'0A000', 'reject a modifying CTE');
check_error(
	q{SELECT pg_cluster_exec('target', 'DELETE FROM public.items RETURNING id')},
	'0A000',
	'reject RETURNING');
check_error(
	q{SELECT pg_cluster_exec('target', 'DELETE FROM public.items; SELECT 1')},
	'0A000',
	'reject multiple statements');

check_error(
	q{BEGIN READ ONLY; SELECT pg_cluster_exec('target', 'DELETE FROM public.items')},
	'25006',
	'a read-only caller cannot issue writes');
check_error(
	q{SELECT * FROM pg_cluster_query('target', 'SELECT 1 WHERE false') AS t(s text)},
	'42804',
	'check result types even without rows');
check_error(
	q{SELECT pg_cluster_exec('target', 'COPY public.items FROM STDIN')},
	'0A000', 'reject client protocol commands');
check_error(
	q{SELECT * FROM pg_cluster_query('target',
        $$SELECT * FROM pg_cluster_query('target','SELECT 1') AS t(i int)$$)
        AS t(i int)},
	'0A000', 'a worker cannot launch another worker');
check_error(
	q{SELECT pg_cluster_exec('target','DELETE FROM public.items','-1')},
	'22023', 'reject invalid timeout');
like(
	slurp_file($node->logfile),
	qr/statement: DROP INDEX CONCURRENTLY public\.items_idx/,
	'log_statement applies in the target');

# Grant table privileges first, so that a missing check on the target
# function cannot be masked by a table privilege error.
$node->safe_psql('target',
	'GRANT SELECT, INSERT ON items TO regress_cluster');
my $query = q{SELECT * FROM pg_cluster_query('target',
    'SELECT current_user::text, session_user::text, id FROM public.items')
    AS t(u text, s text, id int)};
my $insert = q{SELECT pg_cluster_exec('target',
    'INSERT INTO public.items (id) VALUES (3)')};
my $grant = q{GRANT EXECUTE ON FUNCTION pg_cluster_query(text, text),
    pg_cluster_exec(text, text, text, text) TO regress_cluster};

for my $db ('postgres', 'target')
{
	is( $node->safe_psql(
			$db, q{
SELECT has_function_privilege('regress_cluster',
                              'pg_cluster_query(text,text)', 'EXECUTE'),
       has_function_privilege('regress_cluster',
                              'pg_cluster_exec(text,text,text,text)', 'EXECUTE')}
		),
		'f|f',
		"neither function is public in $db");
	$node->safe_psql($db, $grant);
	if ($db eq 'postgres')
	{
		check_error($query, '42501', 'query needs target grant', @login);
		check_error($insert, '42501', 'exec needs target grant', @login);
	}
}
check_error(q{SELECT pg_cluster_exec('target', 'DELETE FROM public.items')},
	'42501', 'worker needs target table privilege', @login);
is( $node->safe_psql('postgres', $query, extra_params => \@login),
	'regress_cluster|regress_cluster|2',
	'worker uses the login identity and applies row security');
is($node->safe_psql('postgres', $insert, extra_params => \@login),
	'INSERT 0 1', 'insert as the login role');
is($node->safe_psql('target', 'SELECT owner FROM items WHERE id = 3'),
	'regress_cluster', 'target default sees the login role');

check_error(
	"SET row_security = off; $query", '42501',
	'row_security off must not silently filter rows', @login);
$node->safe_psql('postgres', 'REVOKE CONNECT ON DATABASE target FROM PUBLIC');
check_error($query, '42501', 'target CONNECT is required', @login);
$node->safe_psql('postgres', 'GRANT CONNECT ON DATABASE target TO PUBLIC');
check_error("SET ROLE regress_cluster; $query", '42501', 'reject SET ROLE');
$node->safe_psql(
	'postgres', qq{
CREATE FUNCTION run_insert() RETURNS text LANGUAGE sql SECURITY DEFINER
AS \$\$$insert\$\$});
check_error('SELECT run_insert()', '42501', 'reject changed definer', @login);

# Hold the lock through both timeouts and cancellation.  A worker left
# running after cancellation would still be waiting for this lock.
my $locker = $node->background_psql('target');
$locker->query_safe('BEGIN; LOCK TABLE items IN ACCESS EXCLUSIVE MODE');
check_error(
	q{SELECT pg_cluster_exec('target', 'DELETE FROM public.items', '100ms')},
	'55P03',
	'worker honors lock timeout');
check_error(
	q{SELECT pg_cluster_exec('target', 'DELETE FROM public.items', NULL, '100ms')},
	'57014',
	'worker honors statement timeout');

check_error(
	"SET lock_timeout = '100ms'; $query", '55P03',
	'a query uses the caller lock timeout', @login);

my $caller = $node->background_psql('postgres', on_error_stop => 0);
my $pid = $caller->query_safe('SELECT pg_backend_pid()');
$caller->query_until(
	qr/starting/, q{
\echo starting
SELECT pg_cluster_exec('target', 'DELETE FROM public.items');
});
my $waiting = q{
SELECT EXISTS (SELECT FROM pg_locks
               WHERE database = (SELECT oid FROM pg_database
                                 WHERE datname = current_database())
                 AND relation = 'items'::regclass AND NOT granted
                 AND mode = 'RowExclusiveLock')};
$node->poll_query_until('target', $waiting)
  or die 'worker did not wait for the table lock';
my $probe =
  q{SELECT * FROM pg_cluster_query('postgres', 'SELECT 1') AS t(n int)};
check_error($probe, '53000', 'the only worker slot is busy');
is($node->safe_psql('postgres', "SELECT pg_cancel_backend($pid)"),
	't', 'cancel the caller');
is($caller->query(q{\echo :SQLSTATE}), '57014',
	'caller reports cancellation');
is($node->safe_psql('target', $waiting),
	'f', 'worker has stopped before cancellation is reported');
is($node->safe_psql('postgres', $probe), '1', 'worker slot can be reused');
$locker->quit;
$caller->quit;
is($node->safe_psql('target', 'SELECT count(*) FROM items'),
	'3', 'failed commands made no changes');

# Interrupt acknowledgement after the local commit.  The caller must
# distinguish an unknown outcome from successful synchronous replication.
$node->stop;
$node->append_conf(
	'postgresql.conf', q{
wal_level = replica
max_wal_senders = 2
synchronous_commit = on
synchronous_standby_names = 'absent'
});
$node->start;
my $sync_caller = $node->background_psql('postgres', on_error_stop => 0);
$sync_caller->query_until(
	qr/starting/, q{
\echo starting
SELECT pg_cluster_exec('target', 'INSERT INTO public.items (id) VALUES (99)');
});
my $sync_waiter = q{FROM pg_stat_activity
 WHERE backend_type = 'cluster query worker' AND wait_event = 'SyncRep'};
$node->poll_query_until('postgres', "SELECT count(*) = 1 $sync_waiter")
  or die 'worker did not wait for synchronous replication';
is( $node->safe_psql(
		'postgres', "SELECT pg_terminate_backend(pid) $sync_waiter"),
	't',
	'interrupt synchronous replication wait');
is($sync_caller->query(q{\echo :SQLSTATE}),
	'08007', 'absence of a commit acknowledgement means unknown outcome');
$sync_caller->quit;
is($node->safe_psql('target', 'SELECT count(*) FROM items WHERE id = 99'),
	'1', 'the local commit survived the interruption');

done_testing();
