/*****************************************************************************\
 *  billing-weights-test.c - node aware billing weight resolution tests
 *****************************************************************************
 *  Copyright (C) 2026 SchedMD LLC.
 *
 *  This file is part of Slurm, a resource management program.
 *  For details, see <https://slurm.schedmd.com/>.
 *  Please also read the included file: DISCLAIMER.
 *
 *  Slurm is free software; you can redistribute it and/or modify it under
 *  the terms of the GNU General Public License as published by the Free
 *  Software Foundation; either version 2 of the License, or (at your option)
 *  any later version.
 *
 *  In addition, as a special exception, the copyright holders give permission
 *  to link the code of portions of this program with the OpenSSL library under
 *  certain conditions as described in each individual source file, and
 *  distribute linked combinations including the two. You must obey the GNU
 *  General Public License in all respects for all of the code used other than
 *  OpenSSL. If you modify file(s) with this exception, you may extend this
 *  exception to your version of the file, but you are not obligated to do so.
 *  If you delete this exception statement from your version, you must not
 *  distribute the file with this exception.
 *
 *  Slurm is distributed in the hope that it will be useful, but WITHOUT ANY
 *  WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 *  FOR A PARTICULAR PURPOSE.  See the GNU General Public License for more
 *  details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with Slurm; if not, write to the Free Software Foundation, Inc.,
 *  51 Franklin Street, Fifth Floor, Boston, MA 02110-1301  USA.
\*****************************************************************************/

#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "slurm/slurmdb.h"

#include "src/common/assoc_mgr.h"
#include "src/common/bitstring.h"
#include "src/common/log.h"
#include "src/common/macros.h"
#include "src/common/node_conf.h"
#include "src/common/xmalloc.h"
#include "src/common/xstring.h"

#include "src/plugins/priority/weighted/billing_weights.h"

/*
 * Fake TRES registry: cpu, mem and gres/gpu at fixed positions, so the rule
 * strings below resolve to known array positions without a database.
 */
#define TEST_TRES_CNT	3
#define POS_CPU		0
#define POS_MEM		1
#define POS_GPU		2

static slurmdb_tres_rec_t test_tres_recs[TEST_TRES_CNT];
static slurmdb_tres_rec_t *test_tres_ptrs[TEST_TRES_CNT];

static void _setup_tres_registry(void)
{
	test_tres_ptrs[POS_CPU] = &test_tres_recs[POS_CPU];
	test_tres_ptrs[POS_MEM] = &test_tres_recs[POS_MEM];
	test_tres_ptrs[POS_GPU] = &test_tres_recs[POS_GPU];

	test_tres_recs[POS_CPU].type = "cpu";
	test_tres_recs[POS_MEM].type = "mem";
	test_tres_recs[POS_GPU].type = "gres";
	test_tres_recs[POS_GPU].name = "gpu";

	assoc_mgr_tres_array = test_tres_ptrs;
	g_tres_count = TEST_TRES_CNT;
}

/*
 * Set up a node in the (fake) cluster node table. The resolver reads a node's
 * features from its config record, which is what it can reach without the node
 * locks the controller holds while a node reports its state.
 */
static node_record_t *_setup_node(const char *name, const char *features)
{
	node_record_t *node_ptr = xcalloc(1, sizeof(node_record_t));
	config_record_t *config_ptr = xcalloc(1, sizeof(config_record_t));

	node_ptr->name = xstrdup(name);
	node_ptr->index = node_record_count;
	config_ptr->feature = features ? xstrdup(features) : NULL;
	node_ptr->config_ptr = config_ptr;

	node_record_count++;
	xrealloc(node_record_table_ptr,
		 node_record_count * sizeof(node_record_t *));
	node_record_table_ptr[node_ptr->index] = node_ptr;

	return node_ptr;
}

static void _set_params(const char *params)
{
	billing_weights_reconfig(params);
}

static void _check_weights(const char *what, double *got, double expect_cpu,
			   double expect_mem, double expect_gpu)
{
	if (!got)
		fatal("%s: expected weights, got NULL", what);
	if ((got[POS_CPU] != expect_cpu) || (got[POS_MEM] != expect_mem) ||
	    (got[POS_GPU] != expect_gpu))
		fatal("%s: expected cpu=%g mem=%g gpu=%g, got cpu=%g mem=%g "
		      "gpu=%g", what, expect_cpu, expect_mem, expect_gpu,
		      got[POS_CPU], got[POS_MEM], got[POS_GPU]);
}

static void _check_no_weights(const char *what, double *got)
{
	if (got)
		fatal("%s: expected no weights, got cpu=%g", what,
		      got[POS_CPU]);
}

/* Resolve a whole node set, given the indexes of the nodes it holds. */
static double *_resolve_set(const uint32_t *indexes, int cnt)
{
	bitstr_t *bitmap = bit_alloc(node_record_count);
	double *weights;
	int i;

	for (i = 0; i < cnt; i++)
		bit_set(bitmap, indexes[i]);

	weights = billing_weights_node_bitmap(bitmap, false);
	xfree(bitmap);

	return weights;
}

int main(void)
{
	node_record_t *plain, *gpu, *gpu_large, *cn3, *cn9, *big_one;
	uint32_t indexes[2];
	uint64_t tres[TEST_TRES_CNT];
	double *weights;
	double billable;

	_setup_tres_registry();

	plain = _setup_node("plain", "x86");
	gpu = _setup_node("gpu-01", "gpu,x86");
	gpu_large = _setup_node("gpu-large-01", "gpu,large,x86");
	cn3 = _setup_node("cn-3", "x86");
	cn9 = _setup_node("cn-9", "x86");
	big_one = _setup_node("big1", "x86");

	/* No rules at all: nothing is resolved and the caller falls back. */
	if (billing_weights_configured(false))
		fatal("rules reported configured without any configuration");
	_check_no_weights("no rules", billing_weights_node(gpu, false));

	/* An empty PriorityParameters string is not an error. */
	_set_params("");
	if (billing_weights_configured(false))
		fatal("empty PriorityParameters reported rules");

	/* A feature rule matches on the node's configured features. */
	_set_params("billing_weights=gpu:CPU=0.5,GRES/gpu=10.0");
	if (!billing_weights_configured(false))
		fatal("feature rule was not loaded");
	_check_weights("feature rule", billing_weights_node(gpu, false), 0.5, 0.0,
		       10.0);
	_check_no_weights("feature miss", billing_weights_node(plain, false));

	/* Every feature of a rule has to be present on the node. */
	_set_params("billing_weights=gpu+large:CPU=2.0");
	_check_no_weights("feature superset miss", billing_weights_node(gpu, false));
	_check_weights("feature superset match", billing_weights_node(gpu_large, false),
		       2.0, 0.0, 0.0);

	/* The rule with the most features wins, ties go to the first rule. */
	_set_params("billing_weights=gpu:CPU=1.0|gpu+large:CPU=2.0");
	_check_weights("most features wins", billing_weights_node(gpu_large, false),
		       2.0, 0.0, 0.0);
	_check_weights("fewer features loses", billing_weights_node(gpu, false), 1.0,
		       0.0, 0.0);
	_set_params("billing_weights=gpu:CPU=1.0|gpu:CPU=3.0");
	_check_weights("tie goes to the first rule", billing_weights_node(gpu, false),
		       1.0, 0.0, 0.0);

	/* A node name rule overrides every feature rule. */
	_set_params("billing_weights=gpu:CPU=1.0;node_weights=gpu-01:CPU=9.0");
	_check_weights("name rule override", billing_weights_node(gpu, false), 9.0,
		       0.0, 0.0);
	_check_weights("name rule leaves others alone",
		       billing_weights_node(gpu_large, false), 1.0, 0.0, 0.0);

	/* Node name rules match globs, case insensitively, first rule wins. */
	_set_params("node_weights=GPU*:CPU=8.0");
	_check_weights("case insensitive glob", billing_weights_node(gpu, false), 8.0,
		       0.0, 0.0);
	_set_params("node_weights=cn-[0-7]:CPU=3.0|big?:CPU=4.0|*.plain:CPU=7.0");
	_check_weights("range glob", billing_weights_node(cn3, false), 3.0, 0.0, 0.0);
	_check_no_weights("out of range", billing_weights_node(cn9, false));
	_check_weights("single character glob", billing_weights_node(big_one, false),
		       4.0, 0.0, 0.0);
	_check_no_weights("suffix glob does not match",
			  billing_weights_node(plain, false));

	/* The first matching name rule wins over a later one. */
	_set_params("node_weights=cn-*:CPU=1.5|cn-3:CPU=2.5");
	_check_weights("first name rule wins", billing_weights_node(cn3, false), 1.5,
		       0.0, 0.0);

	/* Unusable rules are skipped, the usable ones still apply. */
	_set_params("billing_weights=:CPU=1.0|CPU=2.0|gpu:BOGUS=1.0|gpu:CPU=4.0");
	_check_weights("invalid rules skipped", billing_weights_node(gpu, false), 4.0,
		       0.0, 0.0);

	/* An unknown key is ignored, the known keys still apply. */
	_set_params("bogus_key=whatever;billing_weights=gpu:CPU=5.0");
	_check_weights("unknown key ignored", billing_weights_node(gpu, false), 5.0,
		       0.0, 0.0);

	/* Whitespace inside the quoted value is tolerated. */
	_set_params(" billing_weights = gpu : CPU=6.0,GRES/gpu=1.0 ");
	_check_weights("whitespace tolerated", billing_weights_node(gpu, false), 6.0,
		       0.0, 1.0);

	/* The rules are rebuilt when the string changes, and cleared by NULL. */
	_set_params("billing_weights=gpu:CPU=7.0");
	_check_weights("rebuilt after change", billing_weights_node(gpu, false), 7.0,
		       0.0, 0.0);
	_set_params(NULL);
	if (billing_weights_configured(false))
		fatal("cleared configuration still reports rules");
	_check_no_weights("cleared configuration",
			  billing_weights_node(gpu, false));

	/*
	 * Without a cluster TRES list the TRES names of a rule cannot be
	 * resolved, so the rules wait for a resolver call after assoc_mgr
	 * loaded the TRES instead of being dropped as invalid.
	 */
	{
		uint32_t saved_cnt = g_tres_count;

		g_tres_count = 0;
		_set_params("billing_weights=gpu:CPU=0.5");
		if (billing_weights_configured(false))
			fatal("rules were built without any cluster TRES");
		_check_no_weights("deferred rules",
				  billing_weights_node(gpu, false));
		g_tres_count = saved_cnt;
		if (!billing_weights_configured(false))
			fatal("deferred rules were not built on demand");
		_check_weights("rules built on demand",
			       billing_weights_node(gpu, false), 0.5, 0.0, 0.0);
	}

	/*
	 * A job is only billed with node weights when all of its nodes resolve
	 * to one identical set of weights.
	 */
	_set_params("billing_weights=gpu:CPU=0.5,GRES/gpu=10.0");
	_check_no_weights("empty node set", _resolve_set(NULL, 0));

	indexes[0] = gpu->index;
	_check_weights("single node job", _resolve_set(indexes, 1), 0.5, 0.0,
		       10.0);

	/* The same rule matching two nodes still gives one weight array. */
	_set_params("billing_weights=x86:CPU=1.0");
	indexes[0] = plain->index;
	indexes[1] = gpu->index;
	_check_weights("uniform job", _resolve_set(indexes, 2), 1.0, 0.0, 0.0);

	/* One node outside the rules takes the whole allocation back to the
	 * partition weights. */
	_set_params("billing_weights=gpu:CPU=0.5");
	indexes[0] = gpu->index;
	indexes[1] = plain->index;
	_check_no_weights("job with an unmatched node",
			  _resolve_set(indexes, 2));

	/* Two nodes matching two different weight arrays are heterogeneous. */
	_set_params("billing_weights=gpu:CPU=0.5|x86:CPU=1.0");
	indexes[0] = gpu->index;
	indexes[1] = plain->index;
	_check_no_weights("job with two weight sets",
			  _resolve_set(indexes, 2));

	/* The resolved weights feed the public weighted sum unchanged. */
	_set_params("billing_weights=gpu:CPU=0.5,GRES/gpu=10.0");
	weights = _resolve_set(&(gpu->index), 1);
	_check_weights("job weights", weights, 0.5, 0.0, 10.0);
	tres[POS_CPU] = 4;
	tres[POS_MEM] = 0;
	tres[POS_GPU] = 2;
	billable = assoc_mgr_tres_weighted(tres, weights, 0, true);
	if (billable != 22.0)
		fatal("weighted sum expected 22, got %g", billable);

	/*
	 * Print what a sample configuration resolves to, for manual inspection
	 * of the precedence rules.
	 */
	_set_params("billing_weights=gpu:CPU=0.5,GRES/gpu=10.0|gpu+large:CPU=0.25;"
		    "node_weights=gpu-01:CPU=9.0");
	printf("Sample priority/weighted billing resolution:\n");
	printf("  (PriorityParameters: %s)\n",
	       "billing_weights=gpu:CPU=0.5,GRES/gpu=10.0|gpu+large:CPU=0.25;"
	       "node_weights=gpu-01:CPU=9.0");
	{
		node_record_t *demo[] = { gpu, gpu_large, plain };
		size_t i;

		for (i = 0; i < ARRAY_SIZE(demo); i++) {
			weights = billing_weights_node(demo[i], false);
			if (weights)
				printf("  %-14s cpu=%-6g mem=%-6g gpu=%-6g\n",
				       demo[i]->name, weights[POS_CPU],
				       weights[POS_MEM], weights[POS_GPU]);
			else
				printf("  %-14s no node weights, billed from "
				       "the partition\n", demo[i]->name);
		}
	}

	billing_weights_fini();

	if (billing_weights_configured(false))
		fatal("rules survived billing_weights_fini()");

	return EXIT_SUCCESS;
}
