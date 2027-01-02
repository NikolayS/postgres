# Copyright (c) 2026, PostgreSQL Global Development Group
#
# Three-part relation names, including parsing, cached plans and deparsing.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('node');
$node->init(auth_extra => [ '--create-role' => 'regress_reader' ]);
$node->start;

$node->safe_psql(
	'postgres', q{
CREATE DATABASE inventory;
CREATE USER regress_reader;
CREATE TABLE part (id int, descr text);
INSERT INTO part VALUES (1, 'local');
});
$node->safe_psql(
	'inventory', q{
CREATE TABLE part (id int, obsolete int, descr varchar(16) COLLATE "C");
ALTER TABLE part DROP COLUMN obsolete;
INSERT INTO part VALUES (1, 'remote'), (2, NULL);
CREATE INDEX part_idx ON part (id);
CREATE SCHEMA "Mixed.Case";
CREATE TABLE "Mixed.Case"."has""quotes" ("select" int);
INSERT INTO "Mixed.Case"."has""quotes" VALUES (42);
CREATE TABLE payload (s text, a int[]);
ALTER TABLE payload ALTER COLUMN s SET STORAGE EXTERNAL;
INSERT INTO payload VALUES (repeat('abcdef', 50000), ARRAY[1, 2, 3]);
CREATE TABLE empty_t ();
CREATE VIEW part_numbers AS SELECT id FROM part;
CREATE TABLE names (id int, label name COLLATE "default",
                    labels name[] COLLATE "default");
INSERT INTO names VALUES (1, 'part', ARRAY['test']);
CREATE TYPE mood AS ENUM ('happy');
CREATE TABLE custom (m mood);
CREATE TABLE estimated AS SELECT n id FROM generate_series(1, 73) n;
ANALYZE estimated;
});

is( $node->safe_psql(
		'postgres', q{
SELECT p.descr, inventory.public.part.descr, part.id
FROM postgres.public.part AS p
JOIN inventory.public.part ON p.id = part.id}),
	'local|remote|1',
	'local join and qualified column references');
is( $node->safe_psql(
		'postgres', q{
SELECT inventory.public.part.* FROM inventory.public.part ORDER BY id}),
	"1|remote\n2|",
	'dropped column, typmod, NULL and qualified star');
is( $node->safe_psql(
		'postgres', q{
SELECT x.v FROM inventory."Mixed.Case"."has""quotes" AS x(v)}),
	'42',
	'quoted identifiers and aliases');
is( $node->safe_psql(
		'postgres', q{
SELECT s = repeat('abcdef', 50000), a[2] FROM inventory.public.payload}),
	't|2',
	'external TOAST data is flattened in the target');
is( $node->safe_psql(
		'postgres', q{
SELECT c.relname FROM inventory.pg_catalog.pg_class c
JOIN inventory.pg_catalog.pg_index i ON i.indexrelid = c.oid
WHERE c.relname = 'part_idx'}),
	'part_idx',
	'join two catalogs in a different database');

is( $node->safe_psql(
		'postgres', q{
SELECT public.part.descr, inventory.public.part.descr
FROM postgres.public.part JOIN inventory.public.part
ON postgres.public.part.id = inventory.public.part.id}),
	'local|remote',
	'same unaliased table name in two databases');

like(
	$node->safe_psql(
		'postgres', 'EXPLAIN SELECT * FROM inventory.public.estimated'),
	qr/rows=73 /,
	'use the target row estimate');

$node->safe_psql('postgres',
	'CREATE VIEW saved_estimate AS SELECT * FROM inventory.public.estimated');
like($node->safe_psql('postgres', 'EXPLAIN SELECT * FROM saved_estimate'),
	qr/rows=1000 /, 'a stored view discards the parse-time table estimate');

# pg_dump must preserve original names as well as view aliases.
$node->safe_psql(
	'postgres', q{
CREATE VIEW parts AS SELECT * FROM inventory.public.part AS p(k, label);
CREATE DATABASE restored;
});
my $dump = PostgreSQL::Test::Utils::tempdir() . '/v.sql';
$node->command_ok([ 'pg_dump', '-s', '-t', 'parts', '-f', $dump, 'postgres' ],
	'dump a view with aliased columns');
$node->command_ok(
	[ 'psql', '-X', '-v', 'ON_ERROR_STOP=1', '-f', $dump, 'restored' ],
	'restore the view');
is($node->safe_psql('restored', 'SELECT label FROM parts WHERE k = 1'),
	'remote', 'restored view reads the target');

sub check_error
{
	local $Test::Builder::Level = $Test::Builder::Level + 1;
	my ($sql, $state, @params) = @_;
	my ($ret, $out, $err) = $node->psql('postgres', $sql,
		extra_params => [ '--variable' => 'VERBOSITY=sqlstate', @params ]);
	ok($ret == 3 && $err =~ /ERROR:\s+$state\b/, "reject $sql")
	  or diag("expected $state, got exit $ret, stdout '$out', stderr '$err'");
}

for my $sql (
	'SELECT * FROM ONLY inventory.public.part',
	'SELECT * FROM inventory.public.part FOR UPDATE',
	'SELECT * FROM parts FOR SHARE',
	'SELECT * FROM inventory.public.custom',
	'SELECT count(*) FROM inventory.public.empty_t',
	'BEGIN ISOLATION LEVEL REPEATABLE READ; SELECT * FROM inventory.public.part',
	'DELETE FROM inventory.public.part')
{
	check_error($sql, '0A000');
}
check_error('SELECT * FROM inventory.public.part AS p WHERE part.id = 1',
	'42P01');

check_error('SELECT inventory.public.part.id FROM postgres.public.part',
	'42P01');
check_error('SELECT inventory.public.part.* FROM postgres.public.part',
	'42P01');
check_error('SELECT public.part.id FROM inventory.public.part', '42P01');
check_error(
	q{SELECT * FROM pg_cluster_table('inventory','public','part', NULL)
 AS p(id int, descr varchar(16) COLLATE "C") FOR UPDATE}, '0A000');
check_error(
	q{SELECT * FROM pg_cluster_table('inventory','public','part',
 ARRAY[true, NULL]) AS p(id int, descr varchar(16) COLLATE "C")}, '22023');

is( $node->safe_psql(
		'postgres', q{
SELECT count(*) FROM inventory.public.names}),
	'1',
	'omitting a name column preserves its nonstandard collation');
is( $node->safe_psql(
		'postgres', q{
CREATE TEMP TABLE masks (m boolean[]);
INSERT INTO masks VALUES (ARRAY[true,NULL]);
UPDATE masks SET m[2] = false;
SELECT p.id, p.descr IS NULL FROM masks,
 pg_cluster_table('inventory','public','part',m)
 AS p(id int, descr varchar(16) COLLATE "C") WHERE p.id = 1}),
	'1|t',
	'mask with an unused null bitmap');

is( $node->safe_psql(
		'postgres', q{
SELECT count(*) FROM pg_cluster_table(NULL, 'public', 'part', NULL) AS p(id int)}
	),
	'0',
	'a null table identifier gives no rows');
is( $node->safe_psql(
		'postgres', q{
SELECT id, l.descr, r.descr FROM part l FULL JOIN inventory.public.part r
 USING (id) ORDER BY id}),
	"1|local|remote\n2||",
	'merged column and outer join preserve the correct values');
is( $node->safe_psql(
		'postgres', q{
BEGIN;
UPDATE part l SET descr = r.descr FROM inventory.public.part r
 WHERE l.id = r.id RETURNING l.descr;
DELETE FROM part l USING inventory.public.part_numbers r
 WHERE l.id = r.id RETURNING l.id;
ROLLBACK;}),
	"remote\n1",
	'local DML can read remote tables and views');

# Neither describing nor scanning a table requires arbitrary SQL access.
my @login = ('--username' => 'regress_reader');
my $grant =
  'GRANT EXECUTE ON FUNCTION pg_cluster_table(text,text,text,boolean[]) TO regress_reader';
my $sql = 'SELECT id FROM inventory.public.part';
$node->safe_psql(
	'inventory', q{
GRANT SELECT (id) ON part TO regress_reader;
ALTER TABLE part ENABLE ROW LEVEL SECURITY;
CREATE POLICY one_row ON part USING (id = 2);
});
$node->safe_psql('postgres', $grant);
check_error($sql, '42501', @login);
$node->safe_psql('postgres', 'GRANT SELECT ON parts TO regress_reader');
check_error('SELECT * FROM parts', '42501', @login);
$node->safe_psql('inventory', $grant);
is($node->safe_psql('postgres', $sql, extra_params => \@login),
	'2', 'table access honors target row security');

check_error('SELECT * FROM inventory.public.part', '42501', @login);
check_error('SELECT count(*) FROM inventory.public.part WHERE descr IS NULL',
	'42501', @login);
check_error('SELECT * FROM parts', '42501', @login);
is( $node->safe_psql(
		'postgres',
		'SELECT count(*) FROM inventory.public.part',
		extra_params => \@login),
	'1',
	'count with a single column grant');
$node->safe_psql('inventory',
	'GRANT SELECT (descr) ON part TO regress_reader');
is( $node->safe_psql(
		'postgres',
		'SELECT k FROM parts',
		extra_params => \@login),
	'2',
	'view applies the reader privileges and row security');
check_error(
	'CREATE MATERIALIZED VIEW mv AS SELECT * FROM inventory.public.part',
	'42501');
is( $node->safe_psql(
		'postgres', q{
SELECT (SELECT p.descr) FROM inventory.public.part AS p WHERE p.id = 1}),
	'remote',
	'correlated reference selects a target column');
is( $node->safe_psql(
		'postgres', q{
SELECT row_to_json(p) FROM inventory.public.part AS p WHERE id = 1}),
	'{"id":1,"descr":"remote"}',
	'whole-row reference selects all columns');

# A target rename cannot invalidate a plan in the other database.
my $session = $node->background_psql('postgres', on_error_stop => 0);
$session->query_safe(
	'PREPARE scan AS SELECT descr FROM inventory.public.part WHERE id = 1');
is($session->query_safe('EXECUTE scan'), 'remote', 'prepared scan');
$node->safe_psql('inventory', 'ALTER TABLE part RENAME descr TO other');
is($session->query("EXECUTE scan;\n\\echo :SQLSTATE"),
	'42804', 'recheck column names at execution');
$session->quit;

done_testing();
