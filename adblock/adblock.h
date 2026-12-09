/*
 * adblock/adblock.h - built-in blocking with AdGuard / Adblock filter lists.
 *
 * Copyright (c) 2026, NLnet Labs. All rights reserved.
 *
 * This software is open source.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * Redistributions of source code must retain the above copyright notice,
 * this list of conditions and the following disclaimer.
 *
 * Redistributions in binary form must reproduce the above copyright notice,
 * this list of conditions and the following disclaimer in the documentation
 * and/or other materials provided with the distribution.
 *
 * Neither the name of the NLNET LABS nor the names of its contributors may
 * be used to endorse or promote products derived from this software without
 * specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED
 * TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
 * LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
 * NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/**
 * \file
 *
 * Built-in DNS blocking with AdGuard / Adblock-syntax filter lists, as
 * AdGuard DNS (AdGuard Home with urlfilter) filters. Each adblock: clause
 * names a list: url: downloads it, zonefile: keeps the last good copy
 * (and is read at start). All lists together form one rule set, so an
 * exception in one list applies to blocks in another.
 *
 * A client query is checked by its name; if a block rule decides, it is
 * answered with 0.0.0.0 (A), :: (AAAA), an empty answer (HTTPS) or NODATA
 * with an SOA (other types), with the adblock-ttl. If no rule decides,
 * the answer it gets is checked: each CNAME target, A and AAAA address
 * and HTTPS address hint; one that is blocked blocks the query. An
 * exception that matches the query name skips the answer check.
 *
 * Supported: hosts-file lines, plain domains, network rules with "||",
 * "|", "^", "*", "@@", regex rules /.../ (with PCRE2), and the modifiers
 * $important, $badfilter, $dnstype, $denyallow, $client (addresses and
 * CIDRs), $ctag and negated content types; see adguard semantics in
 * adblock.c. Not supported (the rule is skipped and counted):
 * $dnsrewrite, $denyallow with "name.*" entries.
 *
 * Safety: a list that is downloaded again is parsed and checked
 * completely before it replaces the old one, and a list that fails a
 * check is refused while the old one stays (see adblock.c, validation).
 * Names under the forward-, stub-, local- and auth-zones of the config,
 * the TLS names of the forwarders and the hosts of the list urls are never
 * blocked.
 */

#ifndef ADBLOCK_ADBLOCK_H
#define ADBLOCK_ADBLOCK_H
#include "util/locks.h"
struct query_info;
struct reply_info;
struct regional;
struct config_file;
struct adb_regex_scratch;
struct local_zones;
struct views;
struct iter_forwards;
struct iter_hints;

/** longest line taken; a longer line is skipped (and counted) */
#define ADBLOCK_MAX_LINE 4096
/** largest list taken, bytes; also the download limit of a url: list */
#define ADBLOCK_MAX_BYTES (32*1024*1024)
/** longest time a download of a list may take, msec */
#define ADBLOCK_MAX_TRANSFER_TIME 300000
/** most addresses of hosts rules kept for one name */
#define ADBLOCK_MAX_HOSTS_IP 8

/** counts of what parsing a list did, for the log */
struct adblock_stats {
	/** bytes read */
	size_t bytes;
	/** lines read */
	size_t lines;
	/** comments and empty lines */
	size_t comments;
	/** cosmetic (browser) rules, ignored */
	size_t cosmetic;
	/** hosts rules (hostname entries) */
	size_t hosts;
	/** network rules taken */
	size_t rules;
	/** of those: exceptions (@@) */
	size_t exceptions;
	/** of those: matched by domain lookup (||name^) */
	size_t domain;
	/** of those: scanned patterns */
	size_t patterns;
	/** of those: regex rules */
	size_t regex;
	/** of those: $badfilter rules */
	size_t badfilter;
	/** not taken: a modifier keeps the rule out of DNS */
	size_t skip_modifier;
	/** not taken: unsupported here ($dnsrewrite, $denyallow x.*) */
	size_t skip_unsupported;
	/** not taken: a downloaded list may not restrict a rule to clients
	 * or types ($client, $dnstype, $ctag, $denyallow) */
	size_t skip_untrusted;
	/** hosts entries of a downloaded list that would answer with an
	 * address other than 0.0.0.0, ::, 127.0.0.1 or ::1; they block with
	 * 0.0.0.0 / :: instead */
	size_t hosts_rewritten;
	/** not taken from a downloaded list: rules on a whole top-level
	 * domain, a public suffix, or a partial address */
	size_t skip_tld;
	/** not taken from a downloaded list: pattern and regex rules that
	 * are too broad (all of them with trust: domains) */
	size_t skip_pattern;
	/** not taken from a downloaded list: pattern and regex rules over
	 * the number that are checked on every query (5000 and 64) */
	size_t skip_cap;
	/** not taken: regex that does not compile (or no PCRE2) */
	size_t skip_regex;
	/** not taken: malformed, unknown modifier, too wide */
	size_t skip_invalid;
	/** lines skipped: too long */
	size_t skip_long;
};

/** a parsed filter list; opaque */
struct adb_list;

/** a name that is never blocked (with its subtree) */
struct adb_protect {
	/** the name, lowercase, no trailing dot */
	char* name;
	/** its length */
	size_t len;
};

/** the engine: all lists */
struct adblock {
	/** lock on the lists; queries are checked under a read lock */
	lock_rw_type lock;
	/** the lists; array of num */
	struct adb_list** lists;
	/** number of lists */
	size_t num;
	/** log blocked queries */
	int log;
	/** TTL of blocked answers */
	int ttl;
	/** send the EDE "Blocked" with blocked answers */
	int ede;
	/** names never blocked; array of nprotect */
	struct adb_protect* protect;
	/** the local zones of the daemon: names in them are never blocked
	 * (the config copy of the local-zone names is freed after the local
	 * zones are made); NULL if not set */
	struct local_zones* lz;
	/** the views of the daemon: names in their local zones are never
	 * blocked either; NULL if not set */
	struct views* views;
	/** the forward and stub zones of the daemon (they change at run
	 * time with unbound-control): names in them, except the root, are
	 * never blocked; NULL if not set */
	struct iter_forwards* fwds;
	/** stub zones, see fwds */
	struct iter_hints* hints;
	/** number of protected names */
	size_t nprotect;
};

/** verdict on a name */
enum adblock_verdict {
	/** no rule applies */
	adblock_none = 0,
	/** an exception applies: let it through, do not check further */
	adblock_allow,
	/** a block rule applies */
	adblock_block
};

/** what matched, for the log and the blocked answer */
struct adblock_match {
	/** the verdict */
	enum adblock_verdict verdict;
	/** the list the deciding rule is from */
	char list[64];
	/** the deciding rule, cut to fit */
	char rule[256];
	/** the name or address it matched (query, CNAME target, IP) */
	char what[256];
	/** a hosts rule decided: its IPv4 addresses */
	uint8_t v4[ADBLOCK_MAX_HOSTS_IP][4];
	/** number of those */
	int nv4;
	/** a hosts rule decided: its IPv6 addresses */
	uint8_t v6[ADBLOCK_MAX_HOSTS_IP][16];
	/** number of those */
	int nv6;
};

/**
 * Create the engine.
 * @return NULL on malloc failure.
 */
struct adblock* adblock_create(void);

/**
 * Delete the engine and all lists.
 * @param ab: engine or NULL.
 */
void adblock_delete(struct adblock* ab);

/**
 * Apply the config: adblock-log, adblock-ttl, ede, and the protected
 * names (forward-, stub-, local- and auth-zones, forwarder TLS names, the
 * hosts of the adblock urls).
 * @param ab: engine.
 * @param cfg: config.
 * @return 0 on malloc failure.
 */
int adblock_apply_cfg(struct adblock* ab, struct config_file* cfg);

/** how far a list is trusted (the trust: option of an adblock: clause,
 * for a list from a url; a zonefile-only list is the operator's own) */
enum adb_trust {
	/** all of AdGuard's semantics, as a local list */
	ADB_TRUST_FULL = 0,
	/** rules cannot be restricted to clients or types, hosts lines
	 * answer 0.0.0.0 / :: only, rules on a whole top-level domain or
	 * public suffix are not taken, and pattern and regex rules that
	 * are too broad (they match random names, canaries, or names
	 * under a top-level domain they spell out) are not
	 * taken */
	ADB_TRUST_PARTIAL = 1,
	/** as partial, and no pattern or regex rules at all */
	ADB_TRUST_DOMAINS = 2
};

/**
 * Start parsing a list.
 * @param name: the list's name (its adblock: clause), for the log.
 * @param trust: an enum adb_trust value.
 * @return NULL on malloc failure.
 */
struct adb_list* adb_list_create(const char* name, int trust);

/**
 * Feed list content, in pieces of any size; lines may span pieces.
 * @param l: list being parsed.
 * @param data: content.
 * @param len: length.
 * @return 0 on malloc failure (or the list is refused already; then the
 *	rest is not read).
 */
int adb_list_feed(struct adb_list* l, const uint8_t* data, size_t len);

/**
 * Finish parsing: take the last line and build the lookup structures.
 * @param l: list.
 * @param stats: filled with the counts.
 * @return 0 on malloc failure.
 */
int adb_list_finish(struct adb_list* l, struct adblock_stats* stats);

/**
 * Check a finished list before it is used: content, size, the number of
 * rules, the cost of scanned rules, and
 * that it blocks none of a set of canary names and addresses that no
 * real blocklist blocks (random names, example.com, documentation
 * addresses). Takes the engine's read lock.
 * @param ab: engine (not used for the checks).
 * @param l: the new list, finished.
 * @param why: on refusal, set to the reason (in buf).
 * @param buf: for the reason.
 * @param buflen: its size.
 * @return 1 if the list may be used.
 */
int adblock_validate_list(struct adblock* ab, struct adb_list* l,
	char* buf, size_t buflen);

/**
 * Delete a list.
 * @param l: list or NULL.
 */
void adb_list_delete(struct adb_list* l);

/**
 * Number of network and hosts rules of a list.
 * @param l: list.
 * @return count.
 */
size_t adb_list_count(struct adb_list* l);

/**
 * Log one line with a list's counts.
 * @param name: list name.
 * @param src: where it came from (file or url).
 * @param stats: counts.
 */
void adblock_log_stats(const char* name, const char* src,
	struct adblock_stats* stats);

/**
 * Put a finished, validated list in the engine, replacing the list of
 * that name.
 * @param ab: engine.
 * @param l: the list (the engine owns it now), or NULL to remove the list
 *	of that name.
 * @param name: list name.
 * @return 0 on malloc failure (l is deleted then).
 */
int adblock_set_list(struct adblock* ab, struct adb_list* l,
	const char* name);

/**
 * Check a client query by its name.
 * @param ab: engine.
 * @param qinfo: the query.
 * @param client: client address or NULL (for $client).
 * @param clientlen: its length.
 * @param sc: per-thread regex scratch, created when NULL; the caller
 *	frees it with adb_regex_scratch_delete when the thread ends.
 * @param m: filled with what matched.
 * @return the verdict.
 */
enum adblock_verdict adblock_check_query(struct adblock* ab,
	struct query_info* qinfo, struct sockaddr_storage* client,
	socklen_t clientlen, struct adb_regex_scratch** sc,
	struct adblock_match* m);

/**
 * Check the answer to a client query: unless an exception matches the
 * query name, every CNAME target, A / AAAA address and HTTPS address
 * hint in the answer section.
 * @param ab: engine.
 * @param qinfo: the query.
 * @param rep: the answer.
 * @param client: client address or NULL.
 * @param clientlen: its length.
 * @param sc: per-thread regex scratch, see adblock_check_query.
 * @param m: filled with what matched.
 * @return 1 if the query is blocked.
 */
int adblock_check_reply(struct adblock* ab, struct query_info* qinfo,
	struct reply_info* rep, struct sockaddr_storage* client,
	socklen_t clientlen, struct adb_regex_scratch** sc,
	struct adblock_match* m);

/**
 * Make the answer for a blocked query: 0.0.0.0 for A and :: for AAAA (or
 * the addresses of the hosts rule that decided), an empty answer for
 * HTTPS, NODATA with an SOA for other types; with the engine's TTL.
 * @param ab: engine.
 * @param qinfo: the query.
 * @param m: what matched.
 * @param region: to allocate in.
 * @param timenow: added to the TTLs (the time base of the encoder that
 *	will write it: now for cached answers, 0 for fresh ones).
 * @return the reply, NULL on malloc failure.
 */
struct reply_info* adblock_blocked_reply(struct adblock* ab,
	struct query_info* qinfo, struct adblock_match* m,
	struct regional* region, time_t timenow);

/**
 * Log a block, if adblock-log is on.
 * @param ab: engine.
 * @param m: what matched.
 * @param qinfo: the query.
 * @param client: client address or NULL.
 * @param clientlen: its length.
 */
/**
 * Are lists loaded (the engine checks queries)?
 * @param ab: engine or NULL.
 * @return 1 if there are lists, 0 if not (or no engine).
 */
int adblock_active(struct adblock* ab);

/**
 * Should a blocked answer carry the Blocked EDE (ede: yes at the last
 * config apply)?
 * @param ab: engine or NULL.
 * @return 1 if so.
 */
int adblock_use_ede(struct adblock* ab);

void adblock_log_block(struct adblock* ab, struct adblock_match* m,
	struct query_info* qinfo, struct sockaddr_storage* client,
	socklen_t clientlen);

#endif /* ADBLOCK_ADBLOCK_H */
