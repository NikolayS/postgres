# Copyright (c) 2026, PostgreSQL Global Development Group

"""Tests of pgpyt's server management: configuration, polling, log checks
and replication setup."""

import pytest
from pgpyt.libpq import LibpqError


def test_conf(create_pg):
    node = create_pg(conf={"work_mem": "8MB"})
    assert node.sql("SHOW work_mem") == "8MB"

    # Values are quoted and escaped for the caller.
    node.append_conf(work_mem="16MB", cluster_name="it's")
    node.restart()
    assert node.sql("SHOW work_mem") == "16MB"
    assert node.sql("SHOW cluster_name") == "it's"

    # adjust_conf() replaces every earlier line of a setting, or removes them.
    node.adjust_conf(work_mem="32MB", cluster_name=None)
    node.restart()
    assert node.sql("SHOW work_mem") == "32MB"
    assert node.sql("SHOW cluster_name") == ""

    node.adjust_conf(work_mem="64MB")
    node.reload()
    node.poll_query_until("SHOW work_mem", expected="64MB")


def test_conf_change_of_shared_server(pg):
    pg.append_conf(work_mem="16MB")
    pg.reload()
    pg.poll_query_until("SHOW work_mem", expected="16MB")


def test_conf_change_of_shared_server_was_undone(pg):
    """The previous test's change to the shared server's configuration is
    gone, so tests don't depend on what ran before them."""
    assert pg.sql("SHOW work_mem") == "4MB"


def test_stop_and_start(create_pg):
    node = create_pg()
    node.sql("CREATE TABLE kept AS SELECT 42 AS a")
    node.stop()
    assert not node.is_running()
    with pytest.raises(LibpqError):
        node.sql_oneshot("SELECT 1")
    node.start()
    assert node.is_running()
    assert node.sql("SELECT a FROM kept") == 42


def test_poll_query_until(pg):
    pg.sql("CREATE SEQUENCE poll_seq")
    assert pg.poll_query_until("SELECT nextval('poll_seq') >= 3")
    assert pg.poll_query_until("SELECT nextval('poll_seq') - $1 >= 0", 5)
    assert pg.poll_query_until("SELECT 'done'", expected="done") == "done"

    with pytest.raises(TimeoutError, match="SELECT false"):
        pg.poll_query_until("SELECT false", timeout=0.1)


def test_log_contains(pg):
    with pg.log_contains("division by zero"):
        with pytest.raises(LibpqError):
            pg.sql("SELECT 1/0")

    with pg.log_contains(["division by zero", "SELECT 1/0"], times=1):
        with pytest.raises(LibpqError):
            pg.sql("SELECT 1/0")

    with pg.log_contains("division by zero", times=0):
        pg.sql("SELECT 1")

    # A line that isn't there fails the check. Only lines written during the
    # block count, not the ones from above.
    with pytest.raises(AssertionError, match="not found in log"):
        with pg.log_contains("division by zero"):
            pg.sql("SELECT 1")


def test_streaming_replication(create_pg):
    primary = create_pg("primary", allows_streaming=True)
    standby = create_pg(
        "standby", from_backup=primary.backup(), streaming_primary=primary
    )
    assert standby.sql("SELECT pg_is_in_recovery()")

    primary.sql("CREATE TABLE replicated AS SELECT 42 AS a")
    primary.wait_for_catchup(standby)
    assert standby.sql("SELECT a FROM replicated") == 42

    standby.promote()
    standby.poll_query_until("SELECT NOT pg_is_in_recovery()")
    standby.sql("INSERT INTO replicated VALUES (43)")
    assert primary.sql("SELECT count(*) FROM replicated") == 1
