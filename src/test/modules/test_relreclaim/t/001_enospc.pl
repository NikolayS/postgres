# Copyright (c) 2026, PostgreSQL Global Development Group
#
# Deterministic unit tests for RelReclaimTryFreeSpace() ENOSPC reclamation.

use strict;
use warnings FATAL => 'all';
use File::Path qw(make_path);
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

sub plant_dropfile
{
	my ($tmpdir, $name, $bytes) = @_;
	make_path($tmpdir);
	my $path = "$tmpdir/$name";
	open my $fh, '>:raw', $path or die "open $path: $!";
	truncate($fh, $bytes) or die "truncate $path: $!" if $bytes > 0;
	close $fh or die "close $path: $!";
	return $path;
}

sub count_dropfiles
{
	my ($node, $prefix) = @_;
	return $node->safe_psql(
		'postgres',
		qq{SELECT count(*) FROM pg_ls_tmpdir() WHERE name LIKE '${prefix}%'});
}

# Start with defer_relation_unlink = off and autovacuum = off so the background
# worker and autovacuum cannot race with planted deferred-unlink files.
my $node = PostgreSQL::Test::Cluster->new('enospc');
$node->init;
$node->append_conf(
	'postgresql.conf', qq(
defer_relation_unlink = off
autovacuum = off
));
$node->start;

$node->safe_psql('postgres', 'CREATE EXTENSION test_relreclaim');

my $tmpdir = $node->data_dir . '/base/pgsql_tmp';

# 1. Bounded reclamation: an 8 kB request reclaims only 1 of 4 pending 128 kB
#    files, increments attempts, and preserves errno = ENOSPC.
for my $i (1 .. 4)
{
	plant_dropfile($tmpdir, "pgsql_tmpdrop.5.1000${i}_main.1.1.1.$i", 131072);
}

is( $node->safe_psql(
		'postgres',
		'SELECT retried, next_attempts, errno_preserved FROM test_relreclaim_try_free_space(1663, NULL, 8192, 0, false)'
	),
	't|1|t',
	'RelReclaimTryFreeSpace frees space, advances attempts, and preserves errno');
is(count_dropfiles($node, 'pgsql\_tmpdrop.5.1000'),
	'3',
	'RelReclaimTryFreeSpace is bounded: reclaims 1 of 4 files for 8 kB need');

# 2. Unconditional critical-section attempt cap: even on POSIX where st_dev
#    matches (have_dev == true), simulating an unfixable ENOSPC inside a real
#    critical section (e.g. XLogWrite hitting a quota or inode limit) must stop
#    at 8 attempts instead of draining all staged files.  Use sparse 16 MB
#    files so exponential retry sizing still takes 1 file per attempt and
#    leaves staged files intact after 8 attempts.
for my $i (1 .. 12)
{
	plant_dropfile($tmpdir, "pgsql_tmpdrop.5.200${i}_main.1.1.1.$i",
		16 * 1024 * 1024);
}

my $crit_attempts = 0;
my $crit_retries = 0;
while ($crit_retries < 20)
{
	my $res = $node->safe_psql(
		'postgres',
		"SELECT retried, next_attempts, errno_preserved FROM test_relreclaim_try_free_space(0, 'pg_wal', 8192, $crit_attempts, true)"
	);
	my ($retried, $next, $errno_ok) = split /\|/, $res;
	is($errno_ok, 't', "critical-section call $crit_attempts preserved ENOSPC");
	last if $retried eq 'f';
	$crit_attempts = $next;
	$crit_retries++;
}

is($crit_retries, 8,
	'critical-section ENOSPC retries are unconditionally capped at 8');
cmp_ok(count_dropfiles($node, 'pgsql\_tmpdrop.'),
	'>', 0,
	'unfixable critical-section ENOSPC leaves remaining staged backlog intact');

# 3. Normal-path attempt cap: once attempts reaches 32, RelReclaimTryFreeSpace
#    returns false immediately without touching remaining files.
my $before_cap = count_dropfiles($node, 'pgsql\_tmpdrop.');
is( $node->safe_psql(
		'postgres',
		'SELECT retried, next_attempts, errno_preserved FROM test_relreclaim_try_free_space(1663, NULL, 8192, 32, false)'
	),
	'f|32|t',
	'normal-path ENOSPC retries stop immediately at attempts = 32');
is(count_dropfiles($node, 'pgsql\_tmpdrop.'),
	$before_cap,
	'capped call does not reclaim additional files');

# 4. Drain remaining files via a large needed_bytes request, then verify the
#    0-freed-bytes recent-reclaim one-shot retry terminates at attempts = -1.
is( $node->safe_psql(
		'postgres',
		'SELECT retried, next_attempts, errno_preserved FROM test_relreclaim_try_free_space(1663, NULL, 536870912, 0, false)'
	),
	't|1|t',
	'large needed_bytes request drains remaining staged files');
is(count_dropfiles($node, 'pgsql\_tmpdrop.'),
	'0', 'all planted staged files drained');

is( $node->safe_psql(
		'postgres',
		'SELECT retried, next_attempts, errno_preserved FROM test_relreclaim_try_free_space(1663, NULL, 8192, 0, false)'
	),
	't|-1|t',
	'recent reclamation grants one final retry with attempts = -1');
is( $node->safe_psql(
		'postgres',
		'SELECT retried, next_attempts, errno_preserved FROM test_relreclaim_try_free_space(1663, NULL, 8192, -1, false)'
	),
	'f|-1|t',
	'attempts = -1 terminates immediately with ENOSPC preserved');

# 5. Zero-byte staged files stay bounded per call (RELRECLAIM_ENOSPC_MAX_UNLINKED = 256).
for my $i (1 .. 270)
{
	plant_dropfile($tmpdir, "pgsql_tmpdrop.5.300${i}_main.1.1.1.$i", 0);
}
is( $node->safe_psql(
		'postgres',
		'SELECT retried, next_attempts, errno_preserved FROM test_relreclaim_try_free_space(1663, NULL, 8192, 0, false)'
	),
	't|1|t',
	'zero-byte staged files remain bounded per call');
is(count_dropfiles($node, 'pgsql\_tmpdrop.5.300'),
	'14',
	'zero-byte files hit 256-file per-call bound, leaving 14 of 270 intact');

# Clean up remaining dummy files by enabling the background worker briefly.
$node->append_conf('postgresql.conf', "defer_relation_unlink = on\n");
$node->reload;
$node->poll_query_until('postgres',
	q{SELECT count(*) = 0 FROM pg_ls_tmpdir() WHERE name LIKE 'pgsql\_tmpdrop.%'})
  or die 'worker did not drain leftover test files';

$node->stop;
done_testing();
