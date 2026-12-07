/*****************************************************************************\
 *  tres-billing-test.c - TRES billing weight resolution tests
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
#include "src/common/log.h"
#include "src/common/macros.h"
#include "src/common/node_conf.h"
#include "src/common/read_config.h"
#include "src/common/xmalloc.h"
#include "src/common/xstring.h"

/*
 * Fake TRES registry: cpu, mem and gres/gpu at fixed positions.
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

static void _set_conf_weights(const char *weights_str)
{
	xfree(slurm_conf.tres_billing_weights_by_feature);
	slurm_conf.tres_billing_weights_by_feature =
		weights_str ? xstrdup(weights_str) : NULL;
}

static double *_mk_weights(double cpu, double mem, double gpu)
{
	double *weights = xcalloc(TEST_TRES_CNT, sizeof(double));

	weights[POS_CPU] = cpu;
	weights[POS_MEM] = mem;
	weights[POS_GPU] = gpu;

	return weights;
}

static node_record_t *_setup_node(const char *name, const char *features,
				  const char *features_act, double *weights)
{
	node_record_t *node_ptr = xcalloc(1, sizeof(node_record_t));
	config_record_t *config_ptr = xcalloc(1, sizeof(config_record_t));

	node_ptr->name = xstrdup(name);
	node_ptr->features = features ? xstrdup(features) : NULL;
	node_ptr->features_act = features_act ? xstrdup(features_act) : NULL;
	config_ptr->tres_weights = weights;
	config_ptr->tres_weights_cnt = weights ? g_tres_count : 0;
	node_ptr->config_ptr = config_ptr;

	return node_ptr;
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

int main(void)
{
	node_record_t *node_ptr, *gpu_node, *big_node;
	double *node_weights, *cfg_weights;
	uint64_t tres[TEST_TRES_CNT];
	double billable;

	_setup_tres_registry();

	/* No cluster weights and no node weights: no node weights apply. */
	node_ptr = _setup_node("plain", NULL, NULL, NULL);
	if (node_get_billing_weights(node_ptr, false))
		fatal("plain node resolved weights with no configuration");

	/* NodeName TRESWeights apply on their own. */
	cfg_weights = _mk_weights(1.0, 0.01, 0.0);
	gpu_node = _setup_node("gpu-node", "gpu", NULL, cfg_weights);
	node_weights = node_get_billing_weights(gpu_node, false);
	_check_weights("node type weights", node_weights, 1.0, 0.01, 0.0);
	if (node_weights != cfg_weights)
		fatal("node type weights did not return the config array");

	/* Feature weights take precedence over node type weights. */
	_set_conf_weights("gpu:CPU=0.5,GRES/gpu=10.0");
	node_weights = node_get_billing_weights(gpu_node, false);
	_check_weights("feature override", node_weights, 0.5, 0.0, 10.0);

	/* An entry matches only when the node has all of its features. */
	_set_conf_weights("gpu,large:CPU=2.0");
	node_weights = node_get_billing_weights(gpu_node, false);
	_check_weights("feature superset miss", node_weights, 1.0, 0.01, 0.0);

	/* Active features are matched, falling back to configured ones. */
	big_node = _setup_node("gpu-large", "gpu", "gpu,large", NULL);
	node_weights = node_get_billing_weights(big_node, false);
	_check_weights("active feature match", node_weights, 2.0, 0.0, 0.0);

	node_ptr = _setup_node("cfg-features", "gpu,large", NULL, NULL);
	node_weights = node_get_billing_weights(node_ptr, false);
	_check_weights("configured feature fallback", node_weights, 2.0, 0.0,
		       0.0);

	/* The entry with the most features wins. */
	_set_conf_weights("gpu:CPU=1.0;gpu,large:CPU=2.0");
	node_weights = node_get_billing_weights(big_node, false);
	_check_weights("most features wins", node_weights, 2.0, 0.0, 0.0);
	node_weights = node_get_billing_weights(gpu_node, false);
	_check_weights("fewer features loses", node_weights, 1.0, 0.0, 0.0);

	/* A tie is broken by the first matching entry. */
	_set_conf_weights("gpu:CPU=1.0;gpu:CPU=3.0");
	node_weights = node_get_billing_weights(gpu_node, false);
	_check_weights("tie goes to first entry", node_weights, 1.0, 0.0,
		       0.0);

	/* Invalid entries are skipped, valid ones still apply. */
	_set_conf_weights(":CPU=1.0;CPU=2.0;gpu:BOGUS=1.0;gpu:CPU=4.0");
	node_weights = node_get_billing_weights(gpu_node, false);
	_check_weights("invalid entries skipped", node_weights, 4.0, 0.0,
		       0.0);

	/* The map is rebuilt when the configured string changes. */
	_set_conf_weights("gpu:CPU=7.0");
	node_weights = node_get_billing_weights(gpu_node, false);
	_check_weights("rebuilt after config change", node_weights, 7.0, 0.0,
		       0.0);
	_set_conf_weights(NULL);
	if (node_get_billing_weights(gpu_node, false) != cfg_weights)
		fatal("cleared config did not fall back to node weights");

	/* A node weight array built for a different TRES count is
	 * rejected, so billing falls back to the partition path. */
	{
		uint32_t saved_cnt = gpu_node->config_ptr->tres_weights_cnt;

		gpu_node->config_ptr->tres_weights_cnt = 0;
		if (node_get_billing_weights(gpu_node, false))
			fatal("stale weight array was accepted");
		gpu_node->config_ptr->tres_weights_cnt = saved_cnt;
		if (node_get_billing_weights(gpu_node, false) != cfg_weights)
			fatal("valid weight array was rejected");
	}

	/* Resolved weights apply to a job's aggregate TRES as expected. */
	_set_conf_weights("gpu:CPU=0.5,GRES/gpu=10.0");
	node_weights = node_get_billing_weights(gpu_node, false);
	tres[POS_CPU] = 4;
	tres[POS_MEM] = 0;
	tres[POS_GPU] = 2;
	billable = assoc_mgr_tres_weighted(tres, node_weights, 0, true);
	if (billable != 22.0)
		fatal("weighted sum expected 22, got %g", billable);

	/*
	 * Print the weights a sample configuration resolves to, for manual
	 * inspection of the precedence rules.
	 */
	_set_conf_weights("gpu:CPU=0.5,GRES/gpu=10.0;gpu,large:CPU=0.25");
	printf("Sample TRESBillingWeightsByFeature resolution:\n");
	printf("  (config: %s)\n",
	       slurm_conf.tres_billing_weights_by_feature);

	{
		struct {
			node_record_t *node_ptr;
			const char *source;
		} demo[] = {
			{ _setup_node("cpu-node", "large", NULL, NULL),
			  "partition TRESBillingWeights or CPU count" },
			{ _setup_node("gpu-node", "gpu", NULL, NULL),
			  "TRESBillingWeightsByFeature[gpu]" },
			{ _setup_node("gpu-large", "gpu", "gpu,large", NULL),
			  "TRESBillingWeightsByFeature[gpu,large]" },
			{ _setup_node("typed-node", "x86", NULL,
				      _mk_weights(1.0, 0.0, 0.0)),
			  "NodeName TRESWeights" },
		};
		size_t i;

		for (i = 0; i < ARRAY_SIZE(demo); i++) {
			node_weights =
				node_get_billing_weights(demo[i].node_ptr, false);
			if (node_weights)
				printf("  %-12s cpu=%-6g mem=%-6g gpu=%-6g "
				       "from %s\n",
				       demo[i].node_ptr->name,
				       node_weights[POS_CPU],
				       node_weights[POS_MEM],
				       node_weights[POS_GPU],
				       demo[i].source);
			else
				printf("  %-12s no node weights, from %s\n",
				       demo[i].node_ptr->name,
				       demo[i].source);
		}
	}

	return EXIT_SUCCESS;
}