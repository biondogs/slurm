/*****************************************************************************\
 *  billing_weights.h - node aware TRES billing weight resolution for the
 *  priority/weighted plugin.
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

#ifndef _PRIORITY_WEIGHTED_BILLING_WEIGHTS_H
#define _PRIORITY_WEIGHTED_BILLING_WEIGHTS_H

#include "slurm/slurm.h"

#include "src/common/list.h"
#include "src/common/node_conf.h"

/*
 * Billing TRES weights resolved per node, so that heterogeneous clusters can
 * bill (and therefore decay) jobs on expensive nodes more heavily without a
 * slurm.conf option of its own and without patching the controller. The rules
 * come from this plugin's PriorityParameters keys:
 *
 *	PriorityParameters="billing_weights=gpu+fast:CPU=0.25,GRES/gpu=10.0|gpu:CPU=0.5;node_weights=cn-[0-7]:CPU=2.0"
 *
 * ';' separates PriorityParameters keys, '|' separates the rules of one key,
 * ':' separates a rule's selector from its TRES weight list, '+' separates the
 * features a feature rule requires, and ',' keeps its usual meaning inside the
 * TRES weight list (the same syntax as TRESBillingWeights). Those separators
 * are chosen so nothing needs escaping: slurm.conf hands the plugin the whole
 * value of PriorityParameters as a single string (see keyvalue_pattern in
 * src/common/parse_config.c, which only breaks a value on a double quote or on
 * whitespace), so ',', ':', ';' and '|' all reach the plugin unchanged.
 * Whitespace inside the value is tolerated but the value must be quoted if it
 * contains any, like every other slurm.conf value.
 *
 * Precedence for a single node: the first matching node_weights rule, then the
 * matching billing_weights rule with the most features (ties go to the
 * configured order), then nothing, which leaves the caller to fall back to the
 * partition's TRESBillingWeights.
 *
 * Locking: the parsed rules are only rebuilt by billing_weights_reconfig(),
 * which the plugin calls from init() and priority_p_reconfig() exactly like it
 * refreshes its own weight_tres array; both run while slurmctld holds the job
 * write lock, which is also held by every reader below. Node features are read
 * from the node's config record, which is only replaced under that same lock.
 *
 * The resolvers take an assoc_mgr_locked flag: they may lazily rebuild the
 * rules after the cluster TRES count changed, and the decay thread reaches
 * them while it already holds the assoc_mgr tres lock. Callers that hold no
 * assoc_mgr lock pass false.
 */

/*
 * billing_weights_reconfig - parse the billing rule keys out of a
 * PriorityParameters string. Cheap to call repeatedly: the parsed rule sets
 * are only rebuilt when a rule string or g_tres_count changed since the last
 * call, so a runtime TRES addition is picked up on the next call too.
 *
 * IN params - slurm_conf.priority_params, may be NULL to clear all rules
 */
extern void billing_weights_reconfig(const char *params);

/* billing_weights_fini - release the parsed rules */
extern void billing_weights_fini(void);

/*
 * billing_weights_configured - did any usable rule get parsed?
 *
 * IN locked - whether the caller already holds the assoc_mgr tres lock
 */
extern bool billing_weights_configured(bool locked);

/*
 * billing_weights_node - resolve one node's billing weights.
 *
 * IN node_ptr - node to resolve
 * IN locked - whether the caller already holds the assoc_mgr tres lock
 * RET - borrowed weight array sized by g_tres_count, for use with
 *       assoc_mgr_tres_weighted(), or NULL when no rule matches this node.
 *       Do not free the returned array.
 */
extern double *billing_weights_node(node_record_t *node_ptr, bool locked);

/*
 * billing_weights_node_bitmap - resolve the billing weights of a whole
 * allocation. Like the cluster wide billing options, a job can only be billed
 * with one weight array, so node level weights apply only when every allocated
 * node resolves to identical weights.
 *
 * IN node_bitmap - the job's allocated nodes, sized by node_record_count
 * IN locked - whether the caller already holds the assoc_mgr tres lock
 * RET - borrowed weight array sized by g_tres_count, or NULL if the nodes are
 *       not covered by one identical set of weights. Do not free it.
 */
extern double *billing_weights_node_bitmap(bitstr_t *node_bitmap,
					    bool locked);

#endif
