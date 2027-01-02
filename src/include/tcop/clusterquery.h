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

extern void ClusterWorkerMain(Datum main_arg);

#endif
