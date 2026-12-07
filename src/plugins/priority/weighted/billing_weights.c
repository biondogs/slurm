/*****************************************************************************\
 *  billing_weights.c - node aware TRES billing weight resolution for the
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

#include "config.h"

#include <ctype.h>
#include <string.h>

#include "src/common/assoc_mgr.h"
#include "src/common/list.h"
#include "src/common/log.h"
#include "src/common/macros.h"
#include "src/common/node_conf.h"
#include "src/common/slurm_protocol_api.h"
#include "src/common/xmalloc.h"
#include "src/common/xstring.h"

#include "billing_weights.h"

#define BILLING_KEY	"billing_weights"
#define NODE_KEY	"node_weights"

#define KEY_SEP		';'	/* between PriorityParameters keys */
#define RULE_SEP	'|'	/* between the rules of one key */
#define WEIGHT_SEP	':'	/* between a rule selector and its weights */
#define FEAT_SEP	'+'	/* between the features one rule requires */

typedef struct {
	char *pattern;		/* node name glob, name rules only */
	char **features;	/* required features, feature rules only */
	int feature_cnt;
	double *weights;	/* sized by g_tres_count */
} bw_rule_t;

/*
 * The parsed rules are only mutated here, i.e. from billing_weights_reconfig()
 * (called by the plugin from init() and priority_p_reconfig(), both of which
 * slurmctld runs while it holds the job write lock) and from the lazy rebuild
 * below, which the resolvers reach while the caller holds that same job lock.
 * The rebuild only ever runs when the cluster TRES count moved, which
 * assoc_mgr changes under the tres lock, so at most one thread can find a
 * stale cache. Resolvers take an assoc_mgr_locked flag for that rebuild: the
 * decay thread already holds the tres lock when it resolves weights, so
 * slurm_get_tres_weight_array() must not try to take it again on that path.
 * A caller outside those locks must serialize the rebuild itself and pass
 * locked = false.
 */
static list_t *bw_node_rules;	/* name rules, in configured order */
static list_t *bw_feat_rules;	/* feature rules, most features first */
static char *bw_params;		/* PriorityParameters the rules came from */
static uint32_t bw_tres_cnt;	/* g_tres_count the weights were built for */
static bool bw_built;

/* _lower - tolower() that is safe for any char value */
static char _lower(char c)
{
	return (char) tolower((unsigned char) c);
}

/*
 * _trim - strip leading and trailing whitespace in place
 *
 * IN/OUT str - string to trim, modified in place
 * RET - pointer into str at the first non whitespace character
 */
static char *_trim(char *str)
{
	char *end;

	xassert(str);

	while (isspace((unsigned char) *str))
		str++;
	end = str + strlen(str);
	while ((end > str) && isspace((unsigned char) end[-1]))
		end--;
	*end = '\0';

	return str;
}

/*
 * _split_list - split a writable string on a delimiter into tokens that
 * point into that string, with a NULL pointer appended at the end
 *
 * IN str - string to split, modified in place
 * IN delim - delimiter character
 * OUT cnt - number of tokens found
 * RET - token array (free the array only, the tokens point into str)
 */
static char **_split_list(char *str, char delim, int *cnt)
{
	char delim_str[2] = { delim, '\0' };
	char **array, *token, *save_ptr = NULL;
	int count = 0;

	xassert(str);
	array = xcalloc(strlen(str) + 2, sizeof(char *));

	token = strtok_r(str, delim_str, &save_ptr);
	while (token) {
		array[count++] = token;
		token = strtok_r(NULL, delim_str, &save_ptr);
	}

	if (cnt)
		*cnt = count;

	return array;
}

/* _rule_free - free one parsed billing weight rule */
static void _rule_free(void *x)
{
	bw_rule_t *rule = (bw_rule_t *) x;
	int i;

	if (!rule)
		return;

	for (i = 0; i < rule->feature_cnt; i++)
		xfree(rule->features[i]);
	xfree(rule->features);
	xfree(rule->pattern);
	xfree(rule->weights);
	xfree(rule);
}

/*
 * _append_feat_rule - insert a feature rule keeping the list sorted by
 * descending feature count, so the most specific rule is found first. Rules
 * with an equal feature count keep their configured order.
 */
static void _append_feat_rule(bw_rule_t *rule)
{
	bw_rule_t *ent;
	list_itr_t *iter;

	if (!bw_feat_rules)
		bw_feat_rules = list_create(_rule_free);

	iter = list_iterator_create(bw_feat_rules);
	while ((ent = list_next(iter))) {
		if (ent->feature_cnt < rule->feature_cnt) {
			list_insert(iter, rule);
			list_iterator_destroy(iter);
			return;
		}
	}
	list_append(bw_feat_rules, rule);
	list_iterator_destroy(iter);
}

/*
 * _parse_rules - parse one key's rule list
 *
 * IN rules_str - '<selector>:<TRES weights>' rules separated by RULE_SEP
 * IN name_rules - set for node name rules, clear for feature rules
 * IN locked - whether the caller already holds the assoc_mgr tres lock
 */
static void _parse_rules(const char *rules_str, bool name_rules, bool locked)
{
	const char rule_sep[2] = { RULE_SEP, '\0' };
	bw_rule_t *rule;
	char *entries, *entry, *work, *selector, *save_ptr = NULL, **features;
	int cnt = 0;

	xassert(rules_str);

	entries = xstrdup(rules_str);
	entry = strtok_r(entries, rule_sep, &save_ptr);
	while (entry) {
		/* work is a copy so entry stays intact for error messages */
		work = xstrdup(_trim(entry));
		selector = strchr(work, WEIGHT_SEP);
		if (!selector || !*(selector + 1)) {
			error("priority/weighted: %s rule '%s' is invalid, "
			      "expected <selector>%c<TRES weights>",
			      name_rules ? NODE_KEY : BILLING_KEY, entry,
			      WEIGHT_SEP);
		} else {
			*selector++ = '\0';
			work = _trim(work);
			selector = _trim(selector);
			rule = xcalloc(1, sizeof(*rule));
			rule->weights = slurm_get_tres_weight_array(selector,
								    g_tres_count,
								    false,
								    locked);
			if (!rule->weights) {
				error("priority/weighted: TRES weights '%s' in "
				      "%s rule '%s' are invalid", selector,
				      name_rules ? NODE_KEY : BILLING_KEY,
				      entry);
				_rule_free(rule);
			} else if (name_rules) {
				if (!*work) {
					error("priority/weighted: %s rule '%s' "
					      "has no node name pattern",
					      NODE_KEY, entry);
					_rule_free(rule);
				} else {
					rule->pattern = xstrdup(work);
					if (!bw_node_rules)
						bw_node_rules =
							list_create(_rule_free);
					list_append(bw_node_rules, rule);
				}
			} else {
				features = _split_list(work, FEAT_SEP, &cnt);
				if (cnt < 1) {
					error("priority/weighted: %s rule '%s' "
					      "requires no features",
					      BILLING_KEY, entry);
					_rule_free(rule);
				} else {
					int i;

					rule->feature_cnt = cnt;
					rule->features =
						xcalloc(cnt + 1,
							sizeof(char *));
					for (i = 0; i < cnt; i++)
						rule->features[i] =
							xstrdup(features[i]);
					_append_feat_rule(rule);
				}
				xfree(features);
			}
		}

		xfree(work);
		entry = strtok_r(NULL, rule_sep, &save_ptr);
	}

	xfree(entries);
}

/*
 * _build - (re)parse the rules of the stored PriorityParameters string.
 *
 * Unknown keys and unusable rules are reported and skipped; a rule list that
 * ends up empty simply leaves the corresponding source of weights unused, so
 * one bad rule can never take the whole plugin's billing down with it.
 */
static void _build(bool locked)
{
	const char key_sep[2] = { KEY_SEP, '\0' };
	char *params, *item, *value, *save_ptr = NULL;

	bw_built = false;

	FREE_NULL_LIST(bw_node_rules);
	FREE_NULL_LIST(bw_feat_rules);

	/*
	 * The TRES names can only be resolved to positions once the cluster
	 * TRES list is known. Don't consume the configuration before that, a
	 * resolver call retries once assoc_mgr has loaded the TRES.
	 */
	if (!g_tres_count) {
		debug("priority/weighted: no cluster TRES yet, deferring "
		      "billing weight rules");
		return;
	}

	bw_built = true;
	bw_tres_cnt = g_tres_count;

	if (!bw_params || !*bw_params)
		return;

	params = xstrdup(bw_params);
	item = strtok_r(params, key_sep, &save_ptr);
	while (item) {
		item = _trim(item);
		if ((value = strchr(item, '='))) {
			*value++ = '\0';
			if (!xstrcasecmp(_trim(item), BILLING_KEY))
				_parse_rules(_trim(value), false, locked);
			else if (!xstrcasecmp(_trim(item), NODE_KEY))
				_parse_rules(_trim(value), true, locked);
			else
				error("priority/weighted: unknown "
				      "PriorityParameters key '%s', expected "
				      "%s or %s", item, BILLING_KEY, NODE_KEY);
		} else if (*item)
			error("priority/weighted: PriorityParameters item '%s' "
			      "has no value", item);

		item = strtok_r(NULL, key_sep, &save_ptr);
	}
	xfree(params);

	if (bw_node_rules)
		debug("priority/weighted: %d %s billing rule(s) loaded",
		      list_count(bw_node_rules), NODE_KEY);
	if (bw_feat_rules)
		debug("priority/weighted: %d %s billing rule(s) loaded",
		      list_count(bw_feat_rules), BILLING_KEY);
}

/*
 * _update - rebuild the parsed rules if they went stale
 *
 * IN locked - whether the caller already holds the assoc_mgr tres lock
 */
static void _update(bool locked)
{
	if (!bw_built || (bw_tres_cnt != g_tres_count))
		_build(locked);
}

/*
 * _class_match - match one bracket expression of a glob against a character
 *
 * IN/OUT pp - on entry the '[' of the class, on exit just past its ']'
 * IN c - character to match, NUL only when the string ran out
 * RET - whether c is (or, for a negated class, is not) in the class
 */
static bool _class_match(const char **pp, char c)
{
	const char *p = *pp + 1;	/* past the '[' */
	bool negate = false, matched = false;

	if (!c)
		return false;
	if (*p == '!') {
		negate = true;
		p++;
	}
	do {
		if (!*p)		/* unterminated class never matches */
			return false;
		if ((p[1] == '-') && p[2]) {
			if ((_lower(*p) <= _lower(c)) &&
			    (_lower(c) <= _lower(p[2])))
				matched = true;
			p += 3;
		} else {
			if (_lower(*p) == _lower(c))
				matched = true;
			p++;
		}
	} while (*p != ']');

	*pp = p + 1;			/* past the ']' */

	return matched != negate;
}

/*
 * _glob_match - case insensitive node name match. '*' matches any run of
 * characters, '?' any single character and '[...]' (or '[!...]') any
 * character of the set or range.
 */
static bool _glob_match(const char *pattern, const char *string)
{
	xassert(pattern);

	if (!string)
		return false;

	while (*pattern) {
		switch (*pattern) {
		case '*':
			while (*pattern == '*')
				pattern++;
			if (!*pattern)
				return true;
			while (*string) {
				if (_glob_match(pattern, string))
					return true;
				string++;
			}
			return _glob_match(pattern, string);
		case '?':
			if (!*string)
				return false;
			pattern++;
			string++;
			break;
		case '[':
		{
			const char *next = pattern;

			if (!_class_match(&next, *string))
				return false;
			pattern = next;
			string++;
			break;
		}
		default:
			if (_lower(*pattern) != _lower(*string))
				return false;
			pattern++;
			string++;
			break;
		}
	}

	return !*string;
}

/*
 * _node_features - the features a node's billing rules are matched against.
 *
 * The config record's feature string is used rather than the node record's
 * features/features_act, which are the node's reported active features. Those
 * are rewritten by node status updates under the node write lock, which this
 * plugin must not take from inside a priority computation: slurmctld takes the
 * job lock before node locks, and inverting that order here would deadlock
 * against a concurrent node update. Config records are only replaced at
 * reconfig, which holds the job write lock this plugin's callers already hold.
 */
static char *_node_features(node_record_t *node_ptr)
{
	if (!node_ptr->config_ptr)
		return NULL;

	return node_ptr->config_ptr->feature;
}

/*
 * _features_match - does the node carry all of the rule's features?
 */
static bool _features_match(bw_rule_t *rule, node_record_t *node_ptr)
{
	char *feature_str, *copy, **node_features;
	bool match = true;
	int cnt = 0, i, j;

	if (!(feature_str = _node_features(node_ptr)) || !*feature_str)
		return false;

	copy = xstrdup(feature_str);
	node_features = _split_list(copy, ',', &cnt);

	for (i = 0; i < rule->feature_cnt; i++) {
		bool found = false;

		for (j = 0; j < cnt; j++) {
			if (!xstrcasecmp(node_features[j], rule->features[i])) {
				found = true;
				break;
			}
		}
		if (!found) {
			match = false;
			break;
		}
	}

	xfree(node_features);
	xfree(copy);		/* the tokens point into copy */

	return match;
}

extern void billing_weights_reconfig(const char *params)
{
	/* The plugin calls this only from init() and priority_p_reconfig(),
	 * where the controller holds no assoc_mgr lock. */
	if (bw_params && params && !xstrcmp(bw_params, params)) {
		_update(false);
		return;
	}

	xfree(bw_params);
	bw_params = params ? xstrdup(params) : NULL;

	_build(false);
}

extern void billing_weights_fini(void)
{
	xfree(bw_params);
	bw_params = NULL;
	bw_built = false;
	bw_tres_cnt = 0;

	FREE_NULL_LIST(bw_node_rules);
	FREE_NULL_LIST(bw_feat_rules);
}

extern bool billing_weights_configured(bool locked)
{
	_update(locked);

	return (bw_node_rules || bw_feat_rules);
}

extern double *billing_weights_node(node_record_t *node_ptr, bool locked)
{
	bw_rule_t *rule;
	list_itr_t *iter;

	xassert(node_ptr);

	_update(locked);

	/* A node name rule is an explicit override, it wins outright. */
	if (bw_node_rules) {
		iter = list_iterator_create(bw_node_rules);
		while ((rule = list_next(iter))) {
			if (_glob_match(rule->pattern, node_ptr->name)) {
				list_iterator_destroy(iter);
				return rule->weights;
			}
		}
		list_iterator_destroy(iter);
	}

	/* bw_feat_rules is sorted by descending feature count. */
	if (bw_feat_rules) {
		iter = list_iterator_create(bw_feat_rules);
		while ((rule = list_next(iter))) {
			if (_features_match(rule, node_ptr)) {
				list_iterator_destroy(iter);
				return rule->weights;
			}
		}
		list_iterator_destroy(iter);
	}

	return NULL;
}

extern double *billing_weights_node_bitmap(bitstr_t *node_bitmap, bool locked)
{
	double *weights = NULL, *tmp_weights;
	node_record_t *node_ptr;
	int index = 0;

	if (!node_bitmap)
		return NULL;

	while ((node_ptr = next_node_bitmap(node_bitmap, &index))) {
		if (!(tmp_weights = billing_weights_node(node_ptr, locked)))
			return NULL;
		if (!weights)
			weights = tmp_weights;
		else if (memcmp(weights, tmp_weights,
				g_tres_count * sizeof(double)))
			return NULL;
		index++;
	}

	return weights;
}
