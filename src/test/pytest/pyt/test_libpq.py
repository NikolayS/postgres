# Copyright (c) 2026, PostgreSQL Global Development Group

"""Tests of pgpyt's libpq wrapper: how query results and parameters are
converted between PostgreSQL and Python, and how errors, warnings and
background queries are reported.

The tests of the framework itself live here, so that a change to it can be
checked without relying on the tests that happen to use the changed part.
"""

import concurrent.futures
import datetime
import decimal
import math
import uuid

import pytest
from pgpyt.libpq import LibpqError, PostgresWarning, UnconsumedResultError


@pytest.mark.parametrize(
    "query, expected",
    [
        ("SELECT 1", 1),
        ("SELECT 9223372036854775807", 9223372036854775807),
        ("SELECT 1.5::float8", 1.5),
        ("SELECT 1.5::numeric", decimal.Decimal("1.5")),
        ("SELECT true", True),
        ("SELECT 'a'", "a"),
        ("SELECT NULL::int", None),
        ("SELECT '\\x00ff'::bytea", b"\x00\xff"),
        ("SELECT '2026-01-02'::date", datetime.date(2026, 1, 2)),
        ("SELECT '10:11:12'::time", datetime.time(10, 11, 12)),
        (
            "SELECT '2026-01-02 10:11:12'::timestamp",
            datetime.datetime(2026, 1, 2, 10, 11, 12),
        ),
        (
            "SELECT '2026-01-02 10:11:12+00'::timestamptz AT TIME ZONE 'UTC'",
            datetime.datetime(2026, 1, 2, 10, 11, 12),
        ),
        ("SELECT '{\"a\": [1, null]}'::jsonb", {"a": [1, None]}),
        (
            "SELECT '00000000-0000-0000-0000-000000000001'::uuid",
            uuid.UUID(int=1),
        ),
    ],
)
def test_result_conversion(pg, query, expected):
    result = pg.sql(query)
    assert result == expected
    assert type(result) is type(expected)


def test_timestamptz_result_is_aware(pg):
    result = pg.sql("SELECT '2026-01-02 10:11:12+00'::timestamptz")
    assert result == datetime.datetime(
        2026, 1, 2, 10, 11, 12, tzinfo=datetime.timezone.utc
    )


@pytest.mark.parametrize(
    "query, expected",
    [
        ("SELECT 'infinity'::timestamptz", "infinity"),
        ("SELECT '-infinity'::timestamp", "-infinity"),
        ("SELECT 'infinity'::date", "infinity"),
        ("SELECT '0044-03-15 BC'::date", "0044-03-15 BC"),
        ("SELECT '10000-01-01'::date", "10000-01-01"),
        # Not the same as 00:00:00, which is what Python 3.14 makes of it.
        ("SELECT '24:00:00'::time", "24:00:00"),
        (
            "SELECT ARRAY['24:00:00', '00:00:00']::time[]",
            ["24:00:00", datetime.time(0)],
        ),
        (
            "SELECT ARRAY['infinity', '2026-01-02 10:11:12+00']::timestamptz[]",
            [
                "infinity",
                datetime.datetime(2026, 1, 2, 10, 11, 12, tzinfo=datetime.timezone.utc),
            ],
        ),
    ],
)
def test_datetime_without_python_equivalent(pg, query, expected):
    """Date/time values that Python's types can't hold come back as text."""
    assert pg.sql(query) == expected


def test_role_valid_until_infinity(pg):
    pg.sql("CREATE ROLE regress_valid_forever VALID UNTIL 'infinity'")
    assert (
        pg.sql(
            "SELECT rolvaliduntil FROM pg_roles"
            " WHERE rolname = 'regress_valid_forever'"
        )
        == "infinity"
    )


def test_datetime_with_non_iso_datestyle(pg):
    with pg.connect() as conn:
        conn.sql("SET datestyle = 'German'")
        assert conn.sql("SELECT '2026-01-02'::date") == "02.01.2026"


def test_float_special_values(pg):
    nan, inf, minus_inf = pg.sql(
        "SELECT 'NaN'::float8, 'Infinity'::float8, '-Infinity'::float8"
    )
    assert math.isnan(nan)
    assert inf == math.inf
    assert minus_inf == -math.inf


@pytest.mark.parametrize(
    "query, expected",
    [
        ("SELECT '{}'::int[]", []),
        ("SELECT ARRAY[1, NULL, 3]", [1, None, 3]),
        ("SELECT ARRAY[[1, 2], [3, 4]]", [[1, 2], [3, 4]]),
        # explicit lower bounds
        ("SELECT '[0:1]={1,2}'::int[]", [1, 2]),
        ("SELECT '[0:1][1:2]={{1,2},{3,4}}'::int[]", [[1, 2], [3, 4]]),
        ("SELECT '[2:3]={\"a=b\",c}'::text[]", ["a=b", "c"]),
        # elements that need quoting or escaping in the array's text form
        (
            "SELECT ARRAY['a,b', 'c}d', 'e\"f', 'g\\h', '', 'NULL', ' x ']",
            ["a,b", "c}d", 'e"f', "g\\h", "", "NULL", " x "],
        ),
        ("SELECT ARRAY[true, false]", [True, False]),
        ("SELECT ARRAY['\\x00ff'::bytea]", [b"\x00\xff"]),
        (
            "SELECT ARRAY['2026-01-02 10:11:12'::timestamp]",
            [datetime.datetime(2026, 1, 2, 10, 11, 12)],
        ),
        ("SELECT ARRAY['{\"a\": [1, \"x,y\"]}'::jsonb]", [{"a": [1, "x,y"]}]),
    ],
)
def test_array_result_conversion(pg, query, expected):
    assert pg.sql(query) == expected


def test_result_shape(pg):
    """sql() unpacks a single value, a single row and a single column."""
    assert pg.sql("SELECT 1") == 1
    assert pg.sql("SELECT 1, 'a'") == (1, "a")
    assert pg.sql("SELECT g FROM generate_series(1, 3) g") == [1, 2, 3]
    assert pg.sql("SELECT g, g * 2 FROM generate_series(1, 2) g") == [(1, 2), (2, 4)]
    assert pg.sql("SELECT 1 WHERE false") == []
    assert pg.sql("SELECT 1", simplify_result=False) == [(1,)]


@pytest.mark.parametrize(
    "query, param, expected",
    [
        ("SELECT $1::text", "a'b", "a'b"),
        ("SELECT $1::text", None, None),
        ("SELECT $1::text", 5, "5"),
        ("SELECT $1::bool", True, True),
        ("SELECT $1::numeric", decimal.Decimal("1.5"), decimal.Decimal("1.5")),
        ("SELECT $1::uuid", uuid.UUID(int=1), uuid.UUID(int=1)),
        ("SELECT $1::date", datetime.date(2026, 1, 2), datetime.date(2026, 1, 2)),
        ("SELECT length($1)", b"\x00\x01", 2),
        # The parameter's type is taken from the Python value.
        ("SELECT pg_typeof($1)::text", 1, "integer"),
        ("SELECT pg_typeof($1)::text", 2**40, "bigint"),
        ("SELECT pg_typeof($1)::text", 2**70, "numeric"),
        ("SELECT pg_typeof($1)::text", 1.5, "double precision"),
        ("SELECT pg_typeof($1)::text", True, "boolean"),
        ("SELECT pg_typeof($1)::text", b"", "bytea"),
    ],
)
def test_param_conversion(pg, query, param, expected):
    assert pg.sql(query, param) == expected


def test_nul_byte_is_rejected(pg):
    """libpq takes NUL-terminated strings, so it would silently send only
    the part before a NUL byte. That must not go unnoticed."""
    with pytest.raises(ValueError, match="query contains a NUL byte"):
        pg.sql("SELECT 1 \0 + 'this part would never reach the server'")
    with pytest.raises(ValueError, match=r"parameter \$2 contains a NUL byte"):
        pg.sql("SELECT $1::text, $2::text", "a", "b\0c")
    with pytest.raises(ValueError, match="query contains a NUL byte"):
        pg.prepare("SELECT 1 \0")
    with pg.prepare("SELECT $1::text") as stmt:
        with pytest.raises(ValueError, match=r"parameter \$1 contains a NUL byte"):
            stmt.exec("a\0b")
    with pytest.raises(ValueError, match="string to escape contains a NUL byte"):
        pg.escape_literal("a\0b")

    # bytea parameters aren't text, and may contain anything.
    assert pg.sql("SELECT $1::bytea", b"a\0b") == b"a\0b"
    assert pg.sql("SELECT 1") == 1


def test_error(pg):
    with pytest.raises(LibpqError, match="division by zero") as excinfo:
        pg.sql("SELECT 1/0")
    assert excinfo.value.sqlstate == "22012"
    assert excinfo.value.severity == "ERROR"

    # The connection is usable afterwards.
    assert pg.sql("SELECT 1") == 1


def test_multiple_statements_are_rejected(pg):
    with pytest.raises(LibpqError, match="multiple commands"):
        pg.sql("SELECT 1; SELECT 2")
    assert pg.sql("SELECT 1") == 1


def test_copy(pg):
    assert pg.sql("COPY (SELECT g FROM generate_series(1, 2) g) TO STDOUT") == b"1\n2\n"

    # An error in the middle of COPY TO leaves the connection usable.
    with pytest.raises(LibpqError, match="division by zero"):
        pg.sql("COPY (SELECT 1/(1-g) FROM generate_series(0, 1) g) TO STDOUT")
    assert pg.sql("SELECT 1") == 1

    # COPY FROM STDIN isn't supported, and says so rather than hanging.
    pg.sql("CREATE TEMP TABLE copy_target (i int)")
    with pytest.raises(NotImplementedError):
        pg.sql("COPY copy_target FROM STDIN")
    assert pg.sql("SELECT 1") == 1


def test_unexpected_warning_fails(pg):
    """A WARNING nobody asked for fails the query that raised it."""
    with pytest.raises(PostgresWarning, match="unexpected") as excinfo:
        pg.sql("DO $$ BEGIN RAISE WARNING 'unexpected'; END $$")
    assert excinfo.value.sqlstate == "01000"


def test_expected_warning(pg):
    """An expected WARNING doesn't get in the way of the query's result."""
    pg.sql(
        """
        CREATE FUNCTION warn_and_return() RETURNS int LANGUAGE plpgsql AS
        $$ BEGIN RAISE WARNING 'expected'; RETURN 42; END $$
        """
    )
    with pytest.warns(PostgresWarning, match="expected"):
        assert pg.sql("SELECT warn_and_return()") == 42


def test_other_warning_while_expecting_one_fails(pg):
    """pytest.warns() only lets the expected WARNING pass. Another one from
    the same statement still fails the query, while a NOTICE doesn't."""
    with pytest.raises(PostgresWarning, match="second"):
        with pytest.warns(PostgresWarning, match="first"):
            pg.sql(
                "DO $$ BEGIN RAISE WARNING 'first'; RAISE WARNING 'second'; END $$"
            )

    with pytest.warns(PostgresWarning, match="first"):
        pg.sql("DO $$ BEGIN RAISE WARNING 'first'; RAISE NOTICE 'second'; END $$")


def test_background_sql(pg):
    """A background query runs while its connection's owner does other
    things, and reports its result, error or warning from result()."""
    pg.sql_batch("CREATE TABLE bg_lock (i int)", "BEGIN", "LOCK TABLE bg_lock")
    with pg.connect() as other:
        blocked = other.background_sql("SELECT count(*) FROM bg_lock")
        pg.wait_for_event("client backend", "relation")
        assert not blocked.done()
        pg.sql("COMMIT")
        assert blocked.result() == 0

        failing = other.background_sql("SELECT 1/0")
        with pytest.raises(LibpqError, match="division by zero"):
            failing.result()

        warning = other.background_sql("DO $$ BEGIN RAISE WARNING 'bg'; END $$")
        with pytest.warns(PostgresWarning, match="bg"):
            warning.result()


def test_close_cancels_background_query(pg):
    """Closing a connection cancels a background query that is still running
    after its result() timed out, rather than waiting for it."""
    pg.sql_batch("CREATE TABLE close_lock (i int)", "BEGIN", "LOCK TABLE close_lock")
    other = pg.connect()
    other.sql("BEGIN")
    blocked = other.background_sql("LOCK TABLE close_lock")
    pg.wait_for_event("client backend", "relation")
    with pytest.raises(concurrent.futures.TimeoutError):
        blocked.result(timeout=0.01)
    other.close()
    with pytest.raises(LibpqError, match="canceling statement"):
        blocked.result()
    pg.sql("ROLLBACK")


def test_failure_in_with_block_cancels_background_query(pg):
    """A test that fails while its connection's background query is blocked
    reports that failure, rather than waiting forever for the query when the
    with block closes the connection."""
    pg.sql_batch("CREATE TABLE with_lock (i int)", "BEGIN", "LOCK TABLE with_lock")
    with pytest.raises(ZeroDivisionError):
        with pg.connect() as other:
            other.sql("BEGIN")
            blocked = other.background_sql("LOCK TABLE with_lock")
            pg.wait_for_event("client backend", "relation")
            1 / 0
    with pytest.raises(LibpqError, match="canceling statement"):
        blocked.result()
    pg.sql("ROLLBACK")


def test_unconsumed_background_result_fails(pg):
    """Forgetting to check the outcome of a background query is an error,
    because the query might have failed."""
    other = pg.connect()
    forgotten = other.background_sql("SELECT 1/0")
    concurrent.futures.wait([forgotten])
    with pytest.raises(UnconsumedResultError, match="never consumed"):
        other.close()
    with pytest.raises(LibpqError, match="division by zero"):
        forgotten.result()
    other.close()
