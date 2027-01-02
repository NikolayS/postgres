/*-------------------------------------------------------------------------
 *
 * clusterquery.h
 *	  Queries in a separate backend in the same PostgreSQL cluster
 *
 * Copyright (c) 2026, PostgreSQL Global Development Group
 *
 * src/include/tcop/clusterquery.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef TCOP_CLUSTERQUERY_H
#define TCOP_CLUSTERQUERY_H

#include "access/tupdesc.h"
#include "nodes/primnodes.h"

extern void ClusterWorkerMain(Datum main_arg);
extern TupleDesc DescribeClusterTable(const RangeVar *relation, float4 *rows);

#endif
