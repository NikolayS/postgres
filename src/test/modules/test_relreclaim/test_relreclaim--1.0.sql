/* src/test/modules/test_relreclaim/test_relreclaim--1.0.sql */

-- complain if script is sourced in psql, rather than via CREATE EXTENSION
\echo Use "CREATE EXTENSION test_relreclaim" to load this file. \quit

CREATE FUNCTION test_relreclaim_try_free_space(
	spc_oid oid,
	target_path text,
	needed_bytes int8,
	attempts int4,
	in_crit_section bool DEFAULT false,
	OUT retried bool,
	OUT next_attempts int4,
	OUT errno_preserved bool)
RETURNS record
AS 'MODULE_PATHNAME'
LANGUAGE C;
