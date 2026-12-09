/*
 * testcode/unitadblock.c - unit test for the adblock filter engine.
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
 * Unit tests for the adblock filter engine (adblock/adblock.h and
 * adblock/adb_regex.h): AdGuard rule semantics (urlfilter v0.23.4 with
 * AdGuard Home v1.0.2), the blocked reply, the answer check, and the
 * validation that keeps a broken or hostile list out.
 *
 * Set UNITADBLOCK_LIST to the path of a real filter list (for example the
 * AdGuard DNS filter) to also check that it is accepted; without it that
 * check is skipped, and says so.
 */

#include "config.h"
#ifdef HAVE_SYS_SOCKET_H
#include <sys/socket.h>
#endif
#ifdef HAVE_NETINET_IN_H
#include <netinet/in.h>
#endif
#ifdef HAVE_ARPA_INET_H
#include <arpa/inet.h>
#endif
#ifdef HAVE_SYS_TIME_H
#include <sys/time.h>
#endif
#include <stdlib.h>
#include <string.h>
#include "testcode/unitmain.h"
#include "adblock/adblock.h"
#include "adblock/adb_regex.h"
#include "util/log.h"
#include "util/regional.h"
#include "util/net_help.h"
#include "util/config_file.h"
#include "util/data/msgreply.h"
#include "util/data/packed_rrset.h"
#include "sldns/rrdef.h"
#include "sldns/str2wire.h"
#include "sldns/sbuffer.h"
#include "sldns/pkthdr.h"

/** failed checks; they are printed as they happen and asserted at the
 * end of each group, so one run shows every mismatch */
static int adb_fails = 0;

/** a check that does not stop the run */
#define CHK(cond, ...) do { testcount++; if(!(cond)) { \
	fprintf(stderr, "unitadblock.c:%d: check failed: ", __LINE__); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); \
	adb_fails++; } } while(0)

/** end of a group: every check in it passed */
#define GROUP_DONE() unit_assert(adb_fails == 0)

/** verdict as text */
static const char*
vstr(enum adblock_verdict v)
{
	return v == adblock_block ? "BLOCK" : v == adblock_allow ? "ALLOW" :
		"none";
}

/** parse a list from text */
static struct adb_list*
parse_list(const char* name, const char* text, size_t len,
	struct adblock_stats* st)
{
	struct adblock_stats s;
	struct adb_list* l = adb_list_create(name, 0);
	unit_assert(l);
	unit_assert(adb_list_feed(l, (const uint8_t*)text, len));
	unit_assert(adb_list_finish(l, st ? st : &s));
	return l;
}

/** add a list to an engine, without validation (the examples of the
 * spec use example.org and the like, which the canaries refuse) */
static void
add_list(struct adblock* ab, const char* name, const char* text)
{
	struct adb_list* l = parse_list(name, text, strlen(text), NULL);
	unit_assert(adblock_set_list(ab, l, name));
}

/** add a downloaded list with a trust level to an engine, without
 * validation */
static void
add_list_trust(struct adblock* ab, const char* name, const char* text,
	int trust, struct adblock_stats* st)
{
	struct adb_list* l = adb_list_create(name, trust);
	struct adblock_stats s;
	unit_assert(l);
	unit_assert(adb_list_feed(l, (const uint8_t*)text, strlen(text)));
	unit_assert(adb_list_finish(l, st ? st : &s));
	unit_assert(adblock_set_list(ab, l, name));
}

/** add a downloaded (untrusted) list to an engine, without validation */
static void
add_list_dl(struct adblock* ab, const char* name, const char* text,
	struct adblock_stats* st)
{
	struct adb_list* l = adb_list_create(name, ADB_TRUST_PARTIAL);
	struct adblock_stats s;
	unit_assert(l);
	unit_assert(adb_list_feed(l, (const uint8_t*)text, strlen(text)));
	unit_assert(adb_list_finish(l, st ? st : &s));
	unit_assert(adblock_set_list(ab, l, name));
}

/** an engine with one list "t" */
static struct adblock*
mk(const char* text)
{
	struct adblock* ab = adblock_create();
	unit_assert(ab);
	add_list(ab, "t", text);
	return ab;
}

/** a client address; @return its length, 0 for NULL */
static socklen_t
mkaddr(struct sockaddr_storage* ss, const char* ip)
{
	memset(ss, 0, sizeof(*ss));
	if(!ip)
		return 0;
	if(strchr(ip, ':')) {
		struct sockaddr_in6* a = (struct sockaddr_in6*)ss;
		a->sin6_family = AF_INET6;
		unit_assert(inet_pton(AF_INET6, ip, &a->sin6_addr) == 1);
		return (socklen_t)sizeof(*a);
	} else {
		struct sockaddr_in* a = (struct sockaddr_in*)ss;
		a->sin_family = AF_INET;
		unit_assert(inet_pton(AF_INET, ip, &a->sin_addr) == 1);
		return (socklen_t)sizeof(*a);
	}
}

/** a query, with storage for its name */
struct tq {
	/** wire name */
	uint8_t dn[LDNS_MAX_DOMAINLEN+1];
	/** the query */
	struct query_info qi;
};

/** fill a query */
static void
mkq(struct tq* q, const char* name, uint16_t type)
{
	size_t dl = sizeof(q->dn);
	memset(&q->qi, 0, sizeof(q->qi));
	unit_assert(sldns_str2wire_dname_buf(name, q->dn, &dl) == 0);
	q->qi.qname = q->dn;
	q->qi.qname_len = dl;
	q->qi.qtype = type;
	q->qi.qclass = LDNS_RR_CLASS_IN;
}

/** check a query name */
static enum adblock_verdict
qry(struct adblock* ab, const char* name, uint16_t type, const char* client,
	struct adblock_match* m)
{
	struct tq q;
	struct sockaddr_storage ss;
	socklen_t sl = mkaddr(&ss, client);
	struct adb_regex_scratch* sc = NULL;
	enum adblock_verdict v;
	mkq(&q, name, type);
	v = adblock_check_query(ab, &q.qi, sl ? &ss : NULL, sl, &sc, m);
	adb_regex_scratch_delete(sc);
	return v;
}

/** one expectation: rules, a query, the verdict */
struct row {
	/** the list text */
	const char* rules;
	/** the query name */
	const char* name;
	/** query type, 0 for A */
	uint16_t type;
	/** client address or NULL */
	const char* client;
	/** 'B' block, 'A' allow, 'N' none */
	char want;
	/** needs regex support */
	int re;
	/** the deciding rule must be this (if not NULL) */
	const char* rule;
};

/** run a table of expectations, each in its own engine */
static void
run_rows(const char* what, struct row* rows, size_t n)
{
	size_t i;
	for(i = 0; i < n; i++) {
		struct row* r = &rows[i];
		struct adblock* ab;
		struct adblock_match m;
		enum adblock_verdict v, want;
		char tp[16];
		if(r->re && !adb_regex_available())
			continue;
		want = r->want == 'B' ? adblock_block : r->want == 'A' ?
			adblock_allow : adblock_none;
		ab = mk(r->rules);
		v = qry(ab, r->name, r->type ? r->type : LDNS_RR_TYPE_A,
			r->client, &m);
		snprintf(tp, sizeof(tp), "%u", (unsigned)(r->type ? r->type :
			LDNS_RR_TYPE_A));
		CHK(v == want, "%s: rules [%s] query %s type %s client %s: "
			"got %s (rule %s), want %s", what, r->rules, r->name,
			tp, r->client ? r->client : "-", vstr(v), m.rule,
			vstr(want));
		if(v == want && r->rule)
			CHK(strcmp(m.rule, r->rule) == 0, "%s: rules [%s] query "
				"%s: deciding rule %s, want %s", what, r->rules,
				r->name, m.rule, r->rule);
		adblock_delete(ab);
	}
}

#define NROWS(a) (sizeof(a)/sizeof((a)[0]))
#define T_A LDNS_RR_TYPE_A
#define T_AAAA LDNS_RR_TYPE_AAAA
#define T_HTTPS LDNS_RR_TYPE_HTTPS
#define T_TXT LDNS_RR_TYPE_TXT
#define T_MX LDNS_RR_TYPE_MX
#define T_CNAME LDNS_RR_TYPE_CNAME

/** spec 1.5: every worked example, each listed host */
static void
worked_examples_test(void)
{
	static struct row rows[] = {
	{"||example.org^", "example.org", 0, NULL, 'B', 0, NULL},
	{"||example.org^", "sub.example.org", 0, NULL, 'B', 0, NULL},
	{"||example.org^", "example.org.evil.com", 0, NULL, 'N', 0, NULL},
	{"||example.org^", "notexample.org", 0, NULL, 'N', 0, NULL},
	{"||example.org^", "example.organic.com", 0, NULL, 'N', 0, NULL},

	{"||direct-specific.com", "direct-specific.com", 0, NULL, 'B', 0, NULL},
	{"||direct-specific.com", "a.direct-specific.com", 0, NULL, 'B', 0, NULL},
	{"||direct-specific.com", "direct-specific.com.evil.net", 0, NULL, 'B', 0, NULL},
	{"||direct-specific.com", "direct-specific.community", 0, NULL, 'B', 0, NULL},
	{"||direct-specific.com", "xdirect-specific.com", 0, NULL, 'N', 0, NULL},

	{"||fxhpaoxqyajvmdg.", "fxhpaoxqyajvmdg.com", 0, NULL, 'B', 0, NULL},
	{"||fxhpaoxqyajvmdg.", "a.fxhpaoxqyajvmdg.net", 0, NULL, 'B', 0, NULL},
	{"||fxhpaoxqyajvmdg.", "fxhpaoxqyajvmdg", 0, NULL, 'N', 0, NULL},

	{".bbelements.com^", "bbelements.com", 0, NULL, 'N', 0, NULL},
	{".bbelements.com^", "go.bbelements.com", 0, NULL, 'B', 0, NULL},
	{".bbelements.com^", "a.b.bbelements.com", 0, NULL, 'B', 0, NULL},
	{".bbelements.com^", "xbbelements.com", 0, NULL, 'N', 0, NULL},

	{"||ads.livetv*.me^", "ads.livetv123.me", 0, NULL, 'B', 0, NULL},
	{"||ads.livetv*.me^", "x.ads.livetv.me", 0, NULL, 'B', 0, NULL},
	{"||ads.livetv*.me^", "ads.livetv.sx.me", 0, NULL, 'B', 0, NULL},
	{"||ads.livetv*.me^", "ads.livetv123.me.org", 0, NULL, 'N', 0, NULL},
	{"||ads.livetv*.me^", "ads.livetv123.mex", 0, NULL, 'N', 0, NULL},

	{"@@||redir.tradedoubler.com^|", "redir.tradedoubler.com", 0, NULL, 'A', 0, NULL},
	{"@@||redir.tradedoubler.com^|", "a.redir.tradedoubler.com", 0, NULL, 'A', 0, NULL},
	{"@@||redir.tradedoubler.com^|", "redir.tradedoubler.com.x", 0, NULL, 'N', 0, NULL},

	{"@@||bcicl.*.evergage.com^|", "bcicl.x.evergage.com", 0, NULL, 'A', 0, NULL},
	{"@@||bcicl.*.evergage.com^|", "bcicl.a.b.evergage.com", 0, NULL, 'A', 0, NULL},
	{"@@||bcicl.*.evergage.com^|", "a.bcicl.x.evergage.com", 0, NULL, 'A', 0, NULL},
	{"@@||bcicl.*.evergage.com^|", "bcicl.evergage.com", 0, NULL, 'N', 0, NULL},

	{"@@||static-v*.trbo.com^|", "static-v1.trbo.com", 0, NULL, 'A', 0, NULL},
	{"@@||static-v*.trbo.com^|", "static-v.trbo.com", 0, NULL, 'A', 0, NULL},
	{"@@||static-v*.trbo.com^|", "x.static-v2.trbo.com", 0, NULL, 'A', 0, NULL},
	{"@@||static-v*.trbo.com^|", "static-x.trbo.com", 0, NULL, 'N', 0, NULL},

	/* as query names; the A answer check is in reply_check_test */
	{"/^188\\.42\\.84\\.\\d{1,3}/", "188.42.84.7", 0, NULL, 'B', 1, NULL},
	{"/^188\\.42\\.84\\.\\d{1,3}/", "1188.42.84.7", 0, NULL, 'N', 1, NULL},
	{"/^188\\.42\\.84\\.\\d{1,3}/", "188.42.84.7xyz", 0, NULL, 'B', 1, NULL},
	{"/^139\\.45\\.197\\.2(4[0-9]|5[0-4]):/", "139.45.197.245", 0, NULL, 'N', 1, NULL},
	{"/^139\\.45\\.197\\.2(4[0-9]|5[0-4]):/", "139.45.197.250.example", 0, NULL, 'N', 1, NULL},

	{"|example.org^", "example.org", 0, NULL, 'B', 0, NULL},
	{"|example.org^", "sub.example.org", 0, NULL, 'N', 0, NULL},
	{"|example.org^", "example.org.evil.com", 0, NULL, 'N', 0, NULL},

	{"example.org", "example.org", 0, NULL, 'B', 0, "0.0.0.0 example.org"},
	{"example.org", "sub.example.org", 0, NULL, 'N', 0, NULL},
	{"example.org", "notexample.org", 0, NULL, 'N', 0, NULL},
	/* the network-rule form, for comparison */
	{"example.org^", "notexample.org", 0, NULL, 'B', 0, NULL},
	{"example.org^", "sub.example.org", 0, NULL, 'B', 0, NULL},

	{"0.0.0.0 example.org", "example.org", 0, NULL, 'B', 0, NULL},
	{"0.0.0.0 example.org", "sub.example.org", 0, NULL, 'N', 0, NULL},
	{"0.0.0.0 example.org", "notexample.org", 0, NULL, 'N', 0, NULL},

	/* as query names; the A answer check is in reply_check_test */
	{"||1.2.3.4^", "1.2.3.4", 0, NULL, 'B', 0, NULL},
	{"||1.2.3.4^", "11.2.3.4", 0, NULL, 'N', 0, NULL},
	{"||1.2.3.4^", "1.2.3.45", 0, NULL, 'N', 0, NULL},
	{"||1.2.3.4^", "a.1.2.3.4", 0, NULL, 'B', 0, NULL},

	{"||example2.org/*", "example2.org", 0, NULL, 'B', 0, NULL},
	{"||example2.org/*", "sub.example2.org", 0, NULL, 'B', 0, NULL},
	{"||example2.org/*", "example2.org.evil.com", 0, NULL, 'N', 0, NULL},
	{"||example2.org/*", "notexample2.org", 0, NULL, 'N', 0, NULL},

	{"://example.org", "example.org", 0, NULL, 'B', 0, NULL},
	{"://example.org", "a.example.org", 0, NULL, 'N', 0, NULL},

	{"/ads.", "ads.example.com", 0, NULL, 'B', 0, NULL},
	{"/ads.", "x.ads.com", 0, NULL, 'N', 0, NULL},

	{"||Example.ORG^", "example.org", 0, NULL, 'B', 0, NULL},
	{"||Example.ORG^", "EXAMPLE.Org", 0, NULL, 'B', 0, NULL},
	{"||Example.ORG^", "sub.example.org", 0, NULL, 'B', 0, NULL},
	/* query names are lowercased */
	{"||example.org^", "WWW.EXAMPLE.ORG", 0, NULL, 'B', 0, NULL},
	};
	unit_show_feature("adblock worked examples (spec 1.5)");
	run_rows("1.5", rows, NROWS(rows));
	GROUP_DONE();
}

/** spec 2.1: the four priority levels, network rules over hosts rules */
static void
priority_test(void)
{
	static struct row rows[] = {
	{"||p.test^\n@@||p.test^", "p.test", 0, NULL, 'A', 0, "@@||p.test^"},
	{"@@||p.test^\n||p.test^", "p.test", 0, NULL, 'A', 0, "@@||p.test^"},
	{"||p.test^$important\n@@||p.test^", "p.test", 0, NULL, 'B', 0,
		"||p.test^$important"},
	{"@@||p.test^\n||p.test^$important", "p.test", 0, NULL, 'B', 0,
		"||p.test^$important"},
	{"||p.test^$important\n@@||p.test^$important", "p.test", 0, NULL,
		'A', 0, "@@||p.test^$important"},
	{"@@||p.test^$important\n||p.test^$important\n||p.test^", "p.test",
		0, NULL, 'A', 0, "@@||p.test^$important"},
	/* scanned rules take part the same way */
	{"*p.test^$important\n@@|p.test^", "p.test", 0, NULL, 'B', 0,
		"*p.test^$important"},
	{"@@*p.test^\n|p.test^", "p.test", 0, NULL, 'A', 0, NULL},
	/* network rules decide before hosts rules */
	{"0.0.0.0 p.test\n@@||p.test^", "p.test", 0, NULL, 'A', 0, NULL},
	{"127.0.0.1 p.test\n@@||p.test^", "p.test", 0, NULL, 'A', 0, NULL},
	{"127.0.0.1 p.test", "p.test", 0, NULL, 'B', 0, "127.0.0.1 p.test"},
	{"127.0.0.1 p.test\n||p.test^", "p.test", 0, NULL, 'B', 0,
		"||p.test^"},
	/* hosts rules block every type */
	{"0.0.0.0 p.test", "p.test", T_MX, NULL, 'B', 0, NULL},
	{"0.0.0.0 p.test", "p.test", T_HTTPS, NULL, 'B', 0, NULL},
	};
	struct adblock* ab;
	struct adblock_match m;
	enum adblock_verdict v;
	unit_show_feature("adblock priority (spec 2.1)");
	run_rows("2.1", rows, NROWS(rows));

	/* an exception in one list applies to a block in another */
	ab = adblock_create();
	add_list(ab, "blocks", "||x.test^\n");
	add_list(ab, "allows", "@@||x.test^\n");
	v = qry(ab, "a.x.test", T_A, NULL, &m);
	CHK(v == adblock_allow && strcmp(m.list, "allows") == 0,
		"cross-list exception: got %s from %s", vstr(v), m.list);
	add_list(ab, "imp", "||x.test^$important\n");
	v = qry(ab, "a.x.test", T_A, NULL, &m);
	CHK(v == adblock_block && strcmp(m.list, "imp") == 0,
		"cross-list important: got %s from %s", vstr(v), m.list);
	/* a list is replaced by name, and removed with NULL */
	add_list(ab, "imp", "! nothing\n||other.test^\n");
	v = qry(ab, "a.x.test", T_A, NULL, &m);
	CHK(v == adblock_allow, "replaced list: got %s", vstr(v));
	unit_assert(adblock_set_list(ab, NULL, "allows"));
	v = qry(ab, "a.x.test", T_A, NULL, &m);
	CHK(v == adblock_block && strcmp(m.list, "blocks") == 0,
		"removed list: got %s from %s", vstr(v), m.list);
	unit_assert(adblock_set_list(ab, NULL, "blocks"));
	unit_assert(adblock_set_list(ab, NULL, "imp"));
	v = qry(ab, "a.x.test", T_A, NULL, &m);
	CHK(v == adblock_none, "no lists: got %s", vstr(v));
	adblock_delete(ab);

	/* the hosts rule addresses for the blocked answer */
	ab = mk("127.0.0.1 h.test\n::1 h.test\n10.0.0.1 h.test\n"
		"127.0.0.1 h.test\n");
	v = qry(ab, "h.test", T_A, NULL, &m);
	CHK(v == adblock_block && m.nv4 == 2 && m.nv6 == 1,
		"hosts addresses: %s nv4 %d nv6 %d", vstr(v), m.nv4, m.nv6);
	adblock_delete(ab);
	GROUP_DONE();
}

/** spec 3: $badfilter, with the several-badfilter quirk */
static void
badfilter_test(void)
{
	static struct row rows[] = {
	{"||b.test^\n||b.test^$badfilter", "b.test", 0, NULL, 'N', 0, NULL},
	{"||b.test^$badfilter\n||b.test^", "x.b.test", 0, NULL, 'N', 0, NULL},
	/* the pattern is compared case-sensitively */
	{"||b.test^\n||B.test^$badfilter", "b.test", 0, NULL, 'B', 0, NULL},
	/* exception against exception only */
	{"@@||b.test^\n||b.test^\n||b.test^$badfilter", "b.test", 0, NULL,
		'A', 0, NULL},
	{"@@||b.test^\n||b.test^\n@@||b.test^$badfilter", "b.test", 0, NULL,
		'B', 0, "||b.test^"},
	/* $important must agree */
	{"||b.test^$important\n||b.test^$badfilter", "b.test", 0, NULL, 'B',
		0, NULL},
	{"||b.test^$important\n||b.test^$important,badfilter", "b.test", 0,
		NULL, 'N', 0, NULL},
	/* $dnstype and $denyallow are not compared */
	{"||b.test^$dnstype=AAAA\n||b.test^$badfilter", "b.test", T_AAAA,
		NULL, 'N', 0, NULL},
	{"||b.test^$denyallow=x.com\n||b.test^$badfilter", "b.test", 0,
		NULL, 'N', 0, NULL},
	/* $client is */
	{"||b.test^$client=192.0.2.9\n||b.test^$badfilter", "b.test", 0,
		"192.0.2.9", 'B', 0, NULL},
	{"||b.test^$client=192.0.2.9\n||b.test^$client=192.0.2.9,badfilter",
		"b.test", 0, "192.0.2.9", 'N', 0, NULL},
	/* option order does not matter */
	{"||b.test^$client=192.0.2.9|192.0.2.8,important\n"
		"||b.test^$badfilter,important,client=192.0.2.8|192.0.2.9",
		"b.test", 0, "192.0.2.9", 'N', 0, NULL},
	/* the badfilter rule must match the request itself */
	{"||b.test^\n||b.test^$badfilter,dnstype=AAAA", "b.test", T_A, NULL,
		'B', 0, NULL},
	{"||b.test^\n||b.test^$badfilter,dnstype=AAAA", "b.test", T_AAAA,
		NULL, 'N', 0, NULL},
	/* identical copies of one badfilter rule behave as one */
	{"||b.test^\n||b.test^$badfilter\n||b.test^$badfilter", "b.test", 0,
		NULL, 'N', 0, NULL},
	/* one badfilter: the other rule still decides */
	{"||q.test^\n|q.test^\n||q.test^$badfilter", "q.test", 0, NULL, 'B',
		0, "|q.test^"},
	/* the quirk: with two different matching badfilter rules a rule
	 * stays cancelled only if both cancel it, so R1 survives */
	{"||q.test^\n||q.test^$badfilter\n|q.test^$badfilter", "q.test", 0,
		NULL, 'B', 0, "||q.test^"},
	{"||q.test^\n|q.test^\n||q.test^$badfilter\n|q.test^$badfilter",
		"q.test", 0, NULL, 'B', 0, NULL},
	/* badfilter does not cancel hosts rules */
	{"0.0.0.0 h.test\nh.test^$badfilter", "h.test", 0, NULL, 'B', 0,
		"0.0.0.0 h.test"},
	};
	struct adblock* ab;
	struct adblock_match m;
	enum adblock_verdict v;
	unit_show_feature("adblock $badfilter (spec 3)");
	run_rows("3", rows, NROWS(rows));
	/* across lists */
	ab = adblock_create();
	add_list(ab, "a", "||c.test^\n");
	add_list(ab, "b", "||c.test^$badfilter\n");
	v = qry(ab, "c.test", T_A, NULL, &m);
	CHK(v == adblock_none, "cross-list badfilter: got %s", vstr(v));
	adblock_delete(ab);
	GROUP_DONE();
}

/** spec 1.3: hosts-rule parsing quirks */
static void
hosts_test(void)
{
	static struct row rows[] = {
	{"0.0.0.0 a.test # c", "a.test", 0, NULL, 'B', 0, NULL},
	/* a '#' cuts the character before it too */
	{"0.0.0.0 a.test#c", "a.tes", 0, NULL, 'B', 0, NULL},
	{"0.0.0.0 a.test#c", "a.test", 0, NULL, 'N', 0, NULL},
	/* a marker after a space is not cosmetic */
	{"0.0.0.0 x.test ## comment", "x.test", 0, NULL, 'B', 0, NULL},
	/* several names, exact only */
	{"0.0.0.0 a.test b.test", "b.test", 0, NULL, 'B', 0, NULL},
	{"0.0.0.0 a.test b.test", "c.b.test", 0, NULL, 'N', 0, NULL},
	{"0.0.0.0\ta.test\t\tb.test", "a.test", 0, NULL, 'B', 0, NULL},
	/* names are compared case-sensitively with the lowercased query */
	{"0.0.0.0 Example.COM", "example.com", 0, NULL, 'N', 0, NULL},
	{"0.0.0.0 Example.COM", "Example.COM", 0, NULL, 'N', 0, NULL},
	/* an underscore fails IsDomainName: an unanchored network rule */
	{"ads_tracker.example.org", "ads_tracker.example.org", 0, NULL, 'B',
		0, NULL},
	{"ads_tracker.example.org", "xads_tracker.example.org.foo", 0, NULL,
		'B', 0, NULL},
	/* an IP alone (numeric TLD): an unanchored network rule */
	{"1.2.3.4", "11.2.3.45", 0, NULL, 'B', 0, NULL},
	{"1.2.3.4", "1.2.3.4", 0, NULL, 'B', 0, NULL},
	/* "@@" + plain domain: an unanchored exception */
	{"||notexample.org^\n@@example.org", "notexample.org", 0, NULL, 'A', 0,
		NULL},
	{"||evil.com^\n@@example.org", "example.org.evil.com", 0, NULL, 'A',
		0, NULL},
	/* IPv6 hosts lines */
	{"2001:db8::5 v6.test", "v6.test", T_AAAA, NULL, 'B', 0, NULL},
	{":: v6.test", "v6.test", T_A, NULL, 'B', 0, NULL},
	/* not an IP (leading zero): no hosts rule for b.test */
	{"010.0.0.1 b.test", "b.test", 0, NULL, 'N', 0, NULL},
	/* a single label that is a domain name is a hosts rule */
	{"localhostx", "localhostx", 0, NULL, 'B', 0, "0.0.0.0 localhostx"},
	{"localhostx", "a.localhostx", 0, NULL, 'N', 0, NULL},
	/* comments, cosmetic rules */
	{"! ||c.test^\n# ||c.test^\nexample.com##.ad", "c.test", 0, NULL, 'N',
		0, NULL},
	{"\xef\xbb\xbf||bom.test^\r\n", "bom.test", 0, NULL, 'B', 0, NULL},
	{"   ||ws.test^   \t", "ws.test", 0, NULL, 'B', 0, NULL},
	};
	struct adblock_stats st;
	struct adb_list* l;
	const char* t;
	unit_show_feature("adblock hosts rules (spec 1.3)");
	run_rows("1.3", rows, NROWS(rows));
	/* what was taken */
	t = "0.0.0.0 a.test b.test\nads_tracker.example.org\n1.2.3.4\n"
		"example.org\n@@example.org\n";
	l = parse_list("s", t, strlen(t), &st);
	CHK(st.hosts == 3 && st.rules == 3 && st.exceptions == 1,
		"hosts stats: hosts %u rules %u exceptions %u",
		(unsigned)st.hosts, (unsigned)st.rules,
		(unsigned)st.exceptions);
	adb_list_delete(l);
	GROUP_DONE();
}

/** spec 4: modifiers */
static void
modifiers_test(void)
{
	static struct row rows[] = {
	/* $dnstype: qtype for queries */
	{"||d.test^$dnstype=AAAA", "d.test", T_A, NULL, 'N', 0, NULL},
	{"||d.test^$dnstype=AAAA", "d.test", T_AAAA, NULL, 'B', 0, NULL},
	{"||d.test^$dnstype=~A", "d.test", T_A, NULL, 'N', 0, NULL},
	{"||d.test^$dnstype=~A", "d.test", T_AAAA, NULL, 'B', 0, NULL},
	{"||d.test^$dnstype=~A", "d.test", T_TXT, NULL, 'B', 0, NULL},
	{"||d.test^$dnstype=a|aaaa", "d.test", T_AAAA, NULL, 'B', 0, NULL},
	{"||d.test^$dnstype=a|aaaa", "d.test", T_MX, NULL, 'N', 0, NULL},
	{"||d.test^$dnstype=CNAME", "d.test", T_A, NULL, 'N', 0, NULL},
	/* invalid $dnstype drops the rule */
	{"||d.test^$dnstype=", "d.test", T_A, NULL, 'N', 0, NULL},
	{"||d.test^$dnstype=none", "d.test", T_A, NULL, 'N', 0, NULL},
	{"||d.test^$dnstype=bogus", "d.test", T_A, NULL, 'N', 0, NULL},
	/* a restriction makes a match-all pattern valid */
	{"*$dnstype=AAAA", "anything.test", T_AAAA, NULL, 'B', 0, NULL},
	{"*$dnstype=AAAA", "anything.test", T_A, NULL, 'N', 0, NULL},
	{"||$dnstype=TXT", "anything.test", T_TXT, NULL, 'B', 0, NULL},
	/* $denyallow */
	{"*$denyallow=good.com", "bad.test", 0, NULL, 'B', 0, NULL},
	{"*$denyallow=good.com", "good.com", 0, NULL, 'N', 0, NULL},
	{"*$denyallow=good.com", "sub.good.com", 0, NULL, 'N', 0, NULL},
	{"*$denyallow=good.com", "notgood.com", 0, NULL, 'B', 0, NULL},
	{"||x.test^$denyallow=a.x.test|b.x.test", "c.x.test", 0, NULL, 'B', 0,
		NULL},
	{"||x.test^$denyallow=a.x.test|b.x.test", "z.b.x.test", 0, NULL, 'N',
		0, NULL},
	{"||x.test^$denyallow=~a.x.test", "c.x.test", 0, NULL, 'N', 0, NULL},
	/* $client: addresses and ranges, v4 and v6 */
	{"||c.test^$client=192.168.1.0/24", "c.test", 0, "192.168.1.5", 'B', 0,
		NULL},
	{"||c.test^$client=192.168.1.0/24", "c.test", 0, "192.168.2.5", 'N', 0,
		NULL},
	{"||c.test^$client=192.168.1.0/24", "c.test", 0, NULL, 'N', 0, NULL},
	{"||c.test^$client=192.168.1.0/24", "c.test", 0, "2001:db8::1", 'N', 0,
		NULL},
	{"||c.test^$client=2001:db8::/32", "c.test", 0, "2001:db8:ff::1", 'B',
		0, NULL},
	{"||c.test^$client=2001:db8::/32", "c.test", 0, "2001:db9::1", 'N', 0,
		NULL},
	{"||c.test^$client=2001:db8::/32", "c.test", 0, "192.168.1.5", 'N', 0,
		NULL},
	{"||c.test^$client='2001:db8::7'", "c.test", 0, "2001:db8::7", 'B', 0,
		NULL},
	{"||c.test^$client=10.0.0.1|2001:db8::7", "c.test", 0, "10.0.0.1", 'B',
		0, NULL},
	{"||c.test^$client=~10.0.0.1", "c.test", 0, "10.0.0.1", 'N', 0, NULL},
	{"||c.test^$client=~10.0.0.1", "c.test", 0, "10.0.0.2", 'B', 0, NULL},
	{"||c.test^$client=~10.0.0.0/8|10.1.2.3", "c.test", 0, "10.1.2.3",
		'N', 0, NULL},
	/* a client name never matches here (clients have no names) */
	{"||c.test^$client=laptop", "c.test", 0, "10.0.0.1", 'N', 0, NULL},
	{"||c.test^$client=~laptop", "c.test", 0, "10.0.0.1", 'B', 0, NULL},
	{"$client=10.9.9.9", "any.test", 0, "10.9.9.9", 'B', 0, NULL},
	{"$client=10.9.9.9", "any.test", 0, "10.9.9.8", 'N', 0, NULL},
	/* $ctag: no tags here */
	{"||t.test^$ctag=device_pc", "t.test", 0, NULL, 'N', 0, NULL},
	{"||t.test^$ctag=~device_pc", "t.test", 0, NULL, 'B', 0, NULL},
	{"||t.test^$ctag=Device", "t.test", 0, NULL, 'N', 0, NULL},
	/* content types */
	{"||s.test^$script", "s.test", 0, NULL, 'N', 0, NULL},
	{"||s.test^$~script", "s.test", 0, NULL, 'B', 0, NULL},
	{"||s.test^$~script,image", "s.test", 0, NULL, 'N', 0, NULL},
	/* not loaded in DNS, or invalid */
	{"||n.test^$third-party", "n.test", 0, NULL, 'N', 0, NULL},
	{"||n.test^$match-case", "n.test", 0, NULL, 'N', 0, NULL},
	{"||n.test^$document", "n.test", 0, NULL, 'N', 0, NULL},
	{"@@||n.test^$document\n||n.test^", "n.test", 0, NULL, 'B', 0, NULL},
	{"||n.test^$domain=a.com", "n.test", 0, NULL, 'N', 0, NULL},
	{"||n.test^$foo", "n.test", 0, NULL, 'N', 0, NULL},
	{"||n.test^$Important", "n.test", 0, NULL, 'N', 0, NULL},
	{"||n.test^$all", "n.test", 0, NULL, 'N', 0, NULL},
	{"||n.test^$dnsrewrite=1.2.3.4", "n.test", 0, NULL, 'N', 0, NULL},
	/* too wide without a restriction */
	{"a*", "a.test", 0, NULL, 'N', 0, NULL},
	{"*", "a.test", 0, NULL, 'N', 0, NULL},
	{"||", "a.test", 0, NULL, 'N', 0, NULL},
	{"*$important", "a.test", 0, NULL, 'N', 0, NULL},
	{"^$dnstype=A", "a.test", 0, NULL, 'N', 0, NULL},
	{"||x.test^$important", "x.test", 0, NULL, 'B', 0, NULL},
	};
	struct adblock_stats st;
	struct adb_list* l;
	const char* t;
	unit_show_feature("adblock modifiers (spec 4)");
	run_rows("4", rows, NROWS(rows));
	t = "||a.test^$dnsrewrite=1.2.3.4\n||b.test^$third-party\n"
		"||c.test^$foo\n||d.test^$denyallow=x.*\n||e.test^$dnstype=A\n";
	l = parse_list("s", t, strlen(t), &st);
	CHK(st.rules == 1 && st.skip_unsupported == 2 &&
		st.skip_modifier == 1 && st.skip_invalid == 1,
		"modifier stats: rules %u unsupported %u modifier %u invalid %u",
		(unsigned)st.rules, (unsigned)st.skip_unsupported,
		(unsigned)st.skip_modifier, (unsigned)st.skip_invalid);
	adb_list_delete(l);
	GROUP_DONE();
}

/** spec 1.4 and 5: regex rules, the shortcut and RE2-only syntax */
static void
regex_test(void)
{
	static struct row rows[] = {
	/* shortcut false negatives that AdGuard has */
	{"/ads|bcdefgh/", "ads.com", 0, NULL, 'N', 1, NULL},
	{"/ads|bcdefgh/", "bcdefgh.com", 0, NULL, 'B', 1, NULL},
	{"/abcx*/", "abc.com", 0, NULL, 'N', 1, NULL},
	{"/abcx*/", "abcx.com", 0, NULL, 'B', 1, NULL},
	{"/\\dabc/", "5abc.com", 0, NULL, 'N', 1, NULL},
	{"/\\dabc/", "d5abc.dabc.com", 0, NULL, 'B', 1, NULL},
	/* a '?' means no shortcut */
	{"/ab?c/", "ac.com", 0, NULL, 'B', 1, NULL},
	/* the shortcut is tested on "http://" + H */
	{"/^tp:/", "tp.com", 0, NULL, 'N', 1, NULL},
	/* case-insensitive, unanchored */
	{"/AdS[0-9]+\\./", "x.ads12.example", 0, NULL, 'B', 1, NULL},
	{"/^ads[0-9]+\\./", "x.ads12.example", 0, NULL, 'N', 1, NULL},
	{"/^ads[0-9]+\\.example$/", "ads12.example", 0, NULL, 'B', 1, NULL},
	/* /.../ with options; a '$' inside a regex without options */
	{"/^opt\\.test$/$dnstype=AAAA", "opt.test", T_AAAA, NULL, 'B', 1,
		NULL},
	{"/^opt\\.test$/$dnstype=AAAA", "opt.test", T_A, NULL, 'N', 1, NULL},
	{"@@/^opt\\.test$/\n||opt.test^", "opt.test", 0, NULL, 'A', 1, NULL},
	/* RE2 rejects these: the rule never matches */
	{"/(?=ads)ads/", "ads.com", 0, NULL, 'N', 1, NULL},
	{"/(?!x)ads/", "ads.com", 0, NULL, 'N', 1, NULL},
	{"/(?<=a)ds/", "ads.com", 0, NULL, 'N', 1, NULL},
	{"/(a)\\1ds/", "aads.com", 0, NULL, 'N', 1, NULL},
	{"/a{,3}ds/", "ads.com", 0, NULL, 'N', 1, NULL},
	{"/a++ds/", "ads.com", 0, NULL, 'N', 1, NULL},
	{"/(?>a)ds/", "ads.com", 0, NULL, 'N', 1, NULL},
	{"/[unclosed/", "unclosed.com", 0, NULL, 'N', 1, NULL},
	/* RE2 syntax that must work */
	{"/^[[:digit:]]+\\.num$/", "123.num", 0, NULL, 'B', 1, NULL},
	/* "\\b" is not stripped: the shortcut is "bxyz", a false
	 * negative AdGuard has too */
	{"/\\bxyz\\b/", "a.xyz.com", 0, NULL, 'N', 1, NULL},
	{"/\\Bxyz\\b/", "a.bxyz.com", 0, NULL, 'B', 1, NULL},
	{"/^(?:ab|cd)\\w{2,}?\\.test$/", "cdxx.test", 0, NULL, 'B', 1, NULL},
	};
	struct adb_regex* re;
	struct adb_regex_scratch* sc;
	const char* err = NULL;
	static const char* refused[] = {"(?=a)", "(?!a)", "(?<=a)b",
		"(?<!a)b", "(a)\\1", "(?<n>a)\\k<n>", "a++", "a*+", "a?+",
		"(?>a)", "(?|a|b)", "(?R)", "(*FAIL)", "\\Ka", "a{,3}", "\\X",
		"(?1)(a)", "(?(1)a|b)", "\\g1", "(?P=n)", "(?#c)a", NULL};
	static const char* fine[] = {"^a$", "[^a-z]", "\\d{1,3}", "(?:a|b)",
		"a*?", "\\bx\\B", "[[:alpha:]]", "(?i)A", "a{2,}", "\\.\\-\\/",
		"(?P<n>a)", "[\\d]", NULL};
	int i;
	unit_show_feature("adblock regex rules (spec 1.4, 5)");
	if(!adb_regex_available()) {
		printf("adblock regex tests SKIPPED: built without PCRE2\n");
		re = adb_regex_compile("a", 1, 1, &err);
		CHK(re == NULL && err != NULL, "no PCRE2: compile must fail");
		GROUP_DONE();
		return;
	}
	run_rows("1.4/5", rows, NROWS(rows));
	for(i = 0; refused[i]; i++) {
		err = NULL;
		re = adb_regex_compile(refused[i], strlen(refused[i]), 1, &err);
		CHK(re == NULL && err != NULL, "regex %s must be refused (RE2 "
			"has no such syntax)", refused[i]);
		adb_regex_free(re);
	}
	for(i = 0; fine[i]; i++) {
		err = NULL;
		re = adb_regex_compile(fine[i], strlen(fine[i]), 1, &err);
		CHK(re != NULL, "regex %s must compile: %s", fine[i],
			err ? err : "");
		adb_regex_free(re);
	}
	/* matching */
	sc = adb_regex_scratch_create();
	unit_assert(sc);
	re = adb_regex_compile("^ab+c$", 6, 1, &err);
	unit_assert(re);
	CHK(adb_regex_match(re, sc, "ABBC", 4) == 1, "icase match");
	CHK(adb_regex_match(re, sc, "abbcx", 5) == 0, "anchored no match");
	CHK(adb_regex_match(re, sc, "xabbc", 5) == 0, "anchored no match");
	adb_regex_free(re);
	re = adb_regex_compile("ab", 2, 0, &err);
	unit_assert(re);
	CHK(adb_regex_match(re, sc, "AB", 2) == 0, "case-sensitive");
	CHK(adb_regex_match(re, sc, "xaby", 4) == 1, "unanchored search");
	adb_regex_free(re);
	/* '$' is the end only, not before a final newline */
	re = adb_regex_compile("a$", 2, 1, &err);
	unit_assert(re);
	CHK(adb_regex_match(re, sc, "a\n", 2) == 0, "dollar end only");
	adb_regex_free(re);
	/* backtracking is bounded: a catastrophic pattern on a long subject
	 * ends quickly, and is no match (0) or hit a limit (-1) */
	{
		char subj[300];
		struct timeval t0, t1;
		double ms;
		int r;
		memset(subj, 'a', sizeof(subj) - 2);
		subj[sizeof(subj)-2] = '!';
		subj[sizeof(subj)-1] = 0;
		re = adb_regex_compile("^(a|aa)+$", 9, 1, &err);
		unit_assert(re);
		gettimeofday(&t0, NULL);
		r = adb_regex_match(re, sc, subj, strlen(subj));
		gettimeofday(&t1, NULL);
		ms = (t1.tv_sec - t0.tv_sec)*1000.0 +
			(t1.tv_usec - t0.tv_usec)/1000.0;
		printf("adblock regex ^(a|aa)+$ on 299 chars: %d in %.2f ms\n",
			r, ms);
		CHK(r != 1 && ms < 1000.0, "catastrophic regex: %d %.1f ms", r,
			ms);
		adb_regex_free(re);
	}
	adb_regex_scratch_delete(sc);
	GROUP_DONE();
}

/** an rrset builder for replies */
struct rb {
	/** region */
	struct regional* region;
	/** rrsets */
	struct ub_packed_rrset_key* k[8];
	/** number */
	size_t n;
};

/** add an rrset of one or two records */
static void
rb_add(struct rb* b, const char* owner, uint16_t type, const uint8_t* rd1,
	size_t l1, const uint8_t* rd2, size_t l2)
{
	struct ub_packed_rrset_key* k = regional_alloc_zero(b->region,
		sizeof(*k));
	struct packed_rrset_data* d;
	size_t count = rd2 ? 2 : 1, i;
	uint8_t dn[LDNS_MAX_DOMAINLEN+1];
	size_t dl = sizeof(dn);
	unit_assert(k && b->n < 8);
	d = regional_alloc_zero(b->region, sizeof(*d) + count *
		(sizeof(size_t) + sizeof(uint8_t*) + sizeof(time_t)));
	unit_assert(d);
	d->rr_len = (size_t*)(d + 1);
	d->rr_data = (uint8_t**)(d->rr_len + count);
	d->rr_ttl = (time_t*)(d->rr_data + count);
	d->count = count;
	d->ttl = 300;
	for(i = 0; i < count; i++) {
		const uint8_t* rd = i == 0 ? rd1 : rd2;
		size_t rl = i == 0 ? l1 : l2;
		d->rr_len[i] = rl + 2;
		d->rr_data[i] = regional_alloc(b->region, rl + 2);
		unit_assert(d->rr_data[i]);
		sldns_write_uint16(d->rr_data[i], (uint16_t)rl);
		memcpy(d->rr_data[i] + 2, rd, rl);
		d->rr_ttl[i] = 300;
	}
	unit_assert(sldns_str2wire_dname_buf(owner, dn, &dl) == 0);
	k->rk.dname = regional_alloc_init(b->region, dn, dl);
	unit_assert(k->rk.dname);
	k->rk.dname_len = dl;
	k->rk.type = htons(type);
	k->rk.rrset_class = htons(LDNS_RR_CLASS_IN);
	k->entry.data = d;
	b->k[b->n++] = k;
}

/** the reply from the rrsets, all in the answer section */
static struct reply_info*
rb_done(struct rb* b)
{
	size_t i;
	struct reply_info* rep = construct_reply_info_base(b->region,
		(uint16_t)(BIT_QR | BIT_RA), 1, 300, 300, 300, 300, b->n, 0, 0,
		b->n, sec_status_insecure, LDNS_EDE_NONE);
	unit_assert(rep);
	for(i = 0; i < b->n; i++)
		rep->rrsets[i] = b->k[i];
	return rep;
}

/** rdata helpers */
static size_t
rd_a(const char* ip, uint8_t* out)
{
	unit_assert(inet_pton(AF_INET, ip, out) == 1);
	return 4;
}
/** AAAA rdata */
static size_t
rd_aaaa(const char* ip, uint8_t* out)
{
	unit_assert(inet_pton(AF_INET6, ip, out) == 1);
	return 16;
}
/** name rdata */
static size_t
rd_name(const char* name, uint8_t* out)
{
	size_t l = LDNS_MAX_DOMAINLEN+1;
	unit_assert(sldns_str2wire_dname_buf(name, out, &l) == 0);
	return l;
}
/** HTTPS rdata: priority 1, target ".", alpn, then ipv4hint and/or
 * ipv6hint with the given addresses (NULL for none) */
static size_t
rd_https(const char* v4a, const char* v4b, const char* v6, uint8_t* out)
{
	size_t p = 0;
	out[p++] = 0; out[p++] = 1;	/* priority */
	out[p++] = 0;			/* target root */
	/* alpn h2 */
	out[p++] = 0; out[p++] = 1; out[p++] = 0; out[p++] = 3;
	out[p++] = 2; out[p++] = 'h'; out[p++] = '2';
	if(v4a) {
		out[p++] = 0; out[p++] = 4; out[p++] = 0;
		out[p++] = v4b ? 8 : 4;
		p += rd_a(v4a, out + p);
		if(v4b)
			p += rd_a(v4b, out + p);
	}
	if(v6) {
		out[p++] = 0; out[p++] = 6; out[p++] = 0; out[p++] = 16;
		p += rd_aaaa(v6, out + p);
	}
	return p;
}

/** check a reply; @return 1 if blocked */
static int
reply_blocked(struct adblock* ab, const char* qname, uint16_t qtype,
	struct reply_info* rep, struct adblock_match* m)
{
	struct tq q;
	struct adb_regex_scratch* sc = NULL;
	int r;
	mkq(&q, qname, qtype);
	r = adblock_check_reply(ab, &q.qi, rep, NULL, 0, &sc, m);
	adb_regex_scratch_delete(sc);
	return r;
}

/** spec 2.4: the answer check */
static void
reply_check_test(void)
{
	struct regional* region = regional_create();
	struct rb b;
	struct adblock* ab;
	struct adblock_match m;
	struct reply_info* rep;
	uint8_t r1[300], r2[300];
	size_t l1, l2;
	int x;
	unit_show_feature("adblock answer check (spec 2.4)");
	unit_assert(region);

	/* a blocked CNAME target */
	ab = mk("||tracker.test^\n");
	memset(&b, 0, sizeof(b)); b.region = region;
	l1 = rd_name("ads.tracker.test", r1);
	rb_add(&b, "www.good.test", T_CNAME, r1, l1, NULL, 0);
	l2 = rd_a("5.6.7.8", r2);
	rb_add(&b, "ads.tracker.test", T_A, r2, l2, NULL, 0);
	rep = rb_done(&b);
	x = reply_blocked(ab, "www.good.test", T_A, rep, &m);
	CHK(x == 1 && strcmp(m.what, "ads.tracker.test") == 0 &&
		strcmp(m.rule, "||tracker.test^") == 0,
		"CNAME target: blocked %d what %s rule %s", x, m.what, m.rule);
	/* an exception on the query name skips the answer check */
	adblock_delete(ab);
	ab = mk("||tracker.test^\n@@||good.test^\n");
	x = reply_blocked(ab, "www.good.test", T_A, rep, &m);
	CHK(x == 0, "exception on qname must skip answer check: %d (%s)", x,
		m.rule);
	/* a block on the query name (lists changed since) blocks */
	adblock_delete(ab);
	ab = mk("||good.test^\n");
	x = reply_blocked(ab, "www.good.test", T_A, rep, &m);
	CHK(x == 1, "block on qname in reply check: %d", x);
	adblock_delete(ab);
	/* $dnstype sees the record type: CNAME, not the qtype A */
	ab = mk("||tracker.test^$dnstype=A\n");
	x = reply_blocked(ab, "www.good.test", T_A, rep, &m);
	CHK(x == 0, "dnstype=A must not block a CNAME target: %d (%s)", x,
		m.rule);
	adblock_delete(ab);
	ab = mk("||tracker.test^$dnstype=CNAME\n");
	x = reply_blocked(ab, "www.good.test", T_A, rep, &m);
	CHK(x == 1, "dnstype=CNAME must block the CNAME target: %d", x);
	CHK(qry(ab, "tracker.test", T_A, NULL, &m) == adblock_none,
		"dnstype=CNAME must not block the A query");
	adblock_delete(ab);
	/* a hosts rule matches a CNAME target exactly */
	ab = mk("0.0.0.0 ads.tracker.test\n");
	x = reply_blocked(ab, "www.good.test", T_A, rep, &m);
	CHK(x == 1, "hosts rule on CNAME target: %d", x);
	adblock_delete(ab);
	ab = mk("0.0.0.0 tracker.test\n");
	x = reply_blocked(ab, "www.good.test", T_A, rep, &m);
	CHK(x == 0, "hosts rule is exact, not a CNAME target parent: %d", x);
	adblock_delete(ab);
	/* the A record of the CNAME target */
	ab = mk("||5.6.7.8^\n");
	x = reply_blocked(ab, "www.good.test", T_A, rep, &m);
	CHK(x == 1 && strcmp(m.what, "5.6.7.8") == 0,
		"A after CNAME: %d %s", x, m.what);
	adblock_delete(ab);

	/* a blocked A address; the spec's ||1.2.3.4^ */
	ab = mk("||1.2.3.4^\n");
	memset(&b, 0, sizeof(b)); b.region = region;
	l1 = rd_a("1.2.3.4", r1);
	rb_add(&b, "ip.test", T_A, r1, l1, NULL, 0);
	rep = rb_done(&b);
	x = reply_blocked(ab, "ip.test", T_A, rep, &m);
	CHK(x == 1 && strcmp(m.what, "1.2.3.4") == 0, "A 1.2.3.4: %d %s", x,
		m.what);
	memset(&b, 0, sizeof(b)); b.region = region;
	l1 = rd_a("11.2.3.4", r1);
	l2 = rd_a("1.2.3.45", r2);
	rb_add(&b, "ip.test", T_A, r1, l1, r2, l2);
	rep = rb_done(&b);
	x = reply_blocked(ab, "ip.test", T_A, rep, &m);
	CHK(x == 0, "A 11.2.3.4 / 1.2.3.45 must not match: %d %s", x, m.rule);
	/* an IPv4-mapped AAAA prints as dotted IPv4 */
	memset(&b, 0, sizeof(b)); b.region = region;
	l1 = rd_aaaa("::ffff:1.2.3.4", r1);
	rb_add(&b, "ip.test", T_AAAA, r1, l1, NULL, 0);
	rep = rb_done(&b);
	x = reply_blocked(ab, "ip.test", T_AAAA, rep, &m);
	CHK(x == 1 && strcmp(m.what, "1.2.3.4") == 0,
		"IPv4-mapped AAAA: %d %s", x, m.what);
	adblock_delete(ab);
	/* IPv6 text: compressed lowercase */
	ab = mk("|2001:db8::7|\n");
	memset(&b, 0, sizeof(b)); b.region = region;
	l1 = rd_aaaa("2001:0DB8:0:0:0:0:0:7", r1);
	rb_add(&b, "ip.test", T_AAAA, r1, l1, NULL, 0);
	rep = rb_done(&b);
	x = reply_blocked(ab, "ip.test", T_AAAA, rep, &m);
	CHK(x == 1 && strcmp(m.what, "2001:db8::7") == 0, "AAAA text: %d %s",
		x, m.what);
	adblock_delete(ab);
	/* a hosts rule on an IP string */
	ab = mk("0.0.0.0 1.2.3.4\n");
	memset(&b, 0, sizeof(b)); b.region = region;
	l1 = rd_a("1.2.3.4", r1);
	rb_add(&b, "ip.test", T_A, r1, l1, NULL, 0);
	rep = rb_done(&b);
	x = reply_blocked(ab, "ip.test", T_A, rep, &m);
	CHK(x == 1, "hosts rule on an IP string: %d", x);
	adblock_delete(ab);

	/* regex rules on answer IPs (spec 1.5) */
	if(adb_regex_available()) {
		ab = mk("/^188\\.42\\.84\\.\\d{1,3}/\n"
			"/^139\\.45\\.197\\.2(4[0-9]|5[0-4]):/\n");
		memset(&b, 0, sizeof(b)); b.region = region;
		l1 = rd_a("139.45.197.245", r1);
		rb_add(&b, "ip.test", T_A, r1, l1, NULL, 0);
		rep = rb_done(&b);
		x = reply_blocked(ab, "ip.test", T_A, rep, &m);
		CHK(x == 0, "139.45.197.245 never matches: %d (%s)", x,
			m.rule);
		memset(&b, 0, sizeof(b)); b.region = region;
		l1 = rd_a("188.42.84.7", r1);
		rb_add(&b, "ip.test", T_A, r1, l1, NULL, 0);
		rep = rb_done(&b);
		x = reply_blocked(ab, "ip.test", T_A, rep, &m);
		CHK(x == 1, "188.42.84.7 answer: %d", x);
		memset(&b, 0, sizeof(b)); b.region = region;
		l1 = rd_a("1.188.42.84", r1);
		rb_add(&b, "ip.test", T_A, r1, l1, NULL, 0);
		rep = rb_done(&b);
		x = reply_blocked(ab, "ip.test", T_A, rep, &m);
		CHK(x == 0, "1.188.42.84 answer: %d", x);
		adblock_delete(ab);
	}

	/* an allowed address does not end the loop */
	ab = mk("@@||1.1.1.1^\n||2.2.2.2^\n");
	memset(&b, 0, sizeof(b)); b.region = region;
	l1 = rd_a("1.1.1.1", r1);
	l2 = rd_a("2.2.2.2", r2);
	rb_add(&b, "two.test", T_A, r1, l1, r2, l2);
	rep = rb_done(&b);
	x = reply_blocked(ab, "two.test", T_A, rep, &m);
	CHK(x == 1 && strcmp(m.what, "2.2.2.2") == 0,
		"second record after an allowed one: %d %s", x, m.what);
	adblock_delete(ab);

	/* $denyallow never matches an IP string */
	ab = mk("||1.2.3.4^$denyallow=good.com\n");
	memset(&b, 0, sizeof(b)); b.region = region;
	l1 = rd_a("1.2.3.4", r1);
	rb_add(&b, "ip.test", T_A, r1, l1, NULL, 0);
	rep = rb_done(&b);
	x = reply_blocked(ab, "ip.test", T_A, rep, &m);
	CHK(x == 0, "denyallow rule on an IP answer must not match: %d", x);
	/* urlfilter matchRequestDomain: an address text never matches,
	 * a query name that looks like an address too (network.go
	 * L652-668, netutil.IsValidIPString on the hostname) */
	CHK(qry(ab, "1.2.3.4", T_A, NULL, &m) == adblock_none,
		"denyallow rule on the name 1.2.3.4 must not match");
	adblock_delete(ab);

	/* HTTPS address hints, with the HTTPS type */
	ab = mk("||9.8.7.6^\n");
	memset(&b, 0, sizeof(b)); b.region = region;
	l1 = rd_https("10.0.0.1", "9.8.7.6", NULL, r1);
	rb_add(&b, "h.test", T_HTTPS, r1, l1, NULL, 0);
	rep = rb_done(&b);
	x = reply_blocked(ab, "h.test", T_HTTPS, rep, &m);
	CHK(x == 1 && strcmp(m.what, "9.8.7.6") == 0, "ipv4hint: %d %s", x,
		m.what);
	adblock_delete(ab);
	ab = mk("||9.8.7.6^$dnstype=A\n");
	x = reply_blocked(ab, "h.test", T_HTTPS, rep, &m);
	CHK(x == 0, "ipv4hint is checked as HTTPS, not A: %d", x);
	adblock_delete(ab);
	ab = mk("||9.8.7.6^$dnstype=HTTPS\n");
	x = reply_blocked(ab, "h.test", T_HTTPS, rep, &m);
	CHK(x == 1, "ipv4hint with dnstype=HTTPS: %d", x);
	adblock_delete(ab);
	ab = mk("|2001:db8::9|\n");
	memset(&b, 0, sizeof(b)); b.region = region;
	l1 = rd_https(NULL, NULL, "2001:db8::9", r1);
	rb_add(&b, "h.test", T_HTTPS, r1, l1, NULL, 0);
	rep = rb_done(&b);
	x = reply_blocked(ab, "h.test", T_HTTPS, rep, &m);
	CHK(x == 1 && strcmp(m.what, "2001:db8::9") == 0, "ipv6hint: %d %s",
		x, m.what);
	adblock_delete(ab);
	/* a truncated HTTPS record is skipped, not read past */
	ab = mk("||9.8.7.6^\n");
	memset(&b, 0, sizeof(b)); b.region = region;
	l1 = rd_https("9.8.7.6", NULL, NULL, r1);
	rb_add(&b, "h.test", T_HTTPS, r1, l1 - 2, NULL, 0);
	rep = rb_done(&b);
	x = reply_blocked(ab, "h.test", T_HTTPS, rep, &m);
	CHK(x == 0, "truncated HTTPS: %d", x);
	adblock_delete(ab);
	/* nothing matches */
	ab = mk("||other.test^\n");
	memset(&b, 0, sizeof(b)); b.region = region;
	l1 = rd_a("192.0.2.1", r1);
	rb_add(&b, "clean.test", T_A, r1, l1, NULL, 0);
	rep = rb_done(&b);
	x = reply_blocked(ab, "clean.test", T_A, rep, &m);
	CHK(x == 0 && m.verdict == adblock_none, "clean answer: %d", x);
	adblock_delete(ab);

	regional_destroy(region);
	GROUP_DONE();
}

/** the data of an rrset */
static struct packed_rrset_data*
rdata_of(struct ub_packed_rrset_key* k)
{
	return (struct packed_rrset_data*)k->entry.data;
}

/** spec 2.3: the blocked reply */
static void
blocked_reply_test(void)
{
	struct regional* region = regional_create();
	struct adblock* ab;
	struct adblock_match m;
	struct reply_info* rep;
	struct packed_rrset_data* d;
	struct tq q;
	static const uint8_t zero16[16] = {0};
	uint8_t want[16];
	unit_show_feature("adblock blocked reply (spec 2.3)");
	unit_assert(region);

	ab = mk("||blk.test^\n127.0.0.1 hosts.test\n::1 hosts6.test\n"
		"10.0.0.1 two.test\n10.0.0.2 two.test\n");
	/* A: 0.0.0.0 with the TTL (default 10) */
	CHK(ab->ttl == 10, "default ttl %d", ab->ttl);
	mkq(&q, "blk.test", T_A);
	CHK(qry(ab, "blk.test", T_A, NULL, &m) == adblock_block, "blk.test");
	rep = adblock_blocked_reply(ab, &q.qi, &m, region, 0);
	unit_assert(rep);
	CHK(FLAGS_GET_RCODE(rep->flags) == LDNS_RCODE_NOERROR &&
		(rep->flags & BIT_QR), "A flags %x", (unsigned)rep->flags);
	CHK(rep->an_numrrsets == 1 && rep->ns_numrrsets == 0 &&
		rep->rrset_count == 1, "A counts %u %u %u",
		(unsigned)rep->an_numrrsets, (unsigned)rep->ns_numrrsets,
		(unsigned)rep->rrset_count);
	d = rdata_of(rep->rrsets[0]);
	CHK(ntohs(rep->rrsets[0]->rk.type) == T_A && d->count == 1 &&
		d->rr_len[0] == 6 && memcmp(d->rr_data[0]+2, zero16, 4) == 0,
		"A 0.0.0.0");
	CHK(d->ttl == 10 && d->rr_ttl[0] == 10 && rep->ttl == 10,
		"A ttl %d %d %d", (int)d->ttl, (int)d->rr_ttl[0],
		(int)rep->ttl);
	CHK(rep->rrsets[0]->rk.dname_len == q.qi.qname_len &&
		memcmp(rep->rrsets[0]->rk.dname, q.qi.qname,
		q.qi.qname_len) == 0, "A owner is the qname");
	/* timenow is added */
	rep = adblock_blocked_reply(ab, &q.qi, &m, region, 1000);
	unit_assert(rep);
	d = rdata_of(rep->rrsets[0]);
	CHK(d->ttl == 1010 && rep->ttl == 1010, "A ttl with timenow %d",
		(int)d->ttl);

	/* AAAA: :: */
	mkq(&q, "blk.test", T_AAAA);
	(void)qry(ab, "blk.test", T_AAAA, NULL, &m);
	rep = adblock_blocked_reply(ab, &q.qi, &m, region, 0);
	unit_assert(rep);
	d = rdata_of(rep->rrsets[0]);
	CHK(rep->an_numrrsets == 1 && ntohs(rep->rrsets[0]->rk.type) ==
		T_AAAA && d->rr_len[0] == 18 &&
		memcmp(d->rr_data[0]+2, zero16, 16) == 0, "AAAA ::");

	/* hosts rule: its addresses */
	mkq(&q, "hosts.test", T_A);
	(void)qry(ab, "hosts.test", T_A, NULL, &m);
	rep = adblock_blocked_reply(ab, &q.qi, &m, region, 0);
	unit_assert(rep);
	d = rdata_of(rep->rrsets[0]);
	rd_a("127.0.0.1", want);
	CHK(d->count == 1 && memcmp(d->rr_data[0]+2, want, 4) == 0,
		"hosts A 127.0.0.1");
	mkq(&q, "two.test", T_A);
	(void)qry(ab, "two.test", T_A, NULL, &m);
	rep = adblock_blocked_reply(ab, &q.qi, &m, region, 0);
	unit_assert(rep);
	d = rdata_of(rep->rrsets[0]);
	CHK(d->count == 2, "hosts two A records: %u", (unsigned)d->count);
	/* AAAA query, only v4 hosts rules: :: */
	mkq(&q, "hosts.test", T_AAAA);
	(void)qry(ab, "hosts.test", T_AAAA, NULL, &m);
	rep = adblock_blocked_reply(ab, &q.qi, &m, region, 0);
	unit_assert(rep);
	d = rdata_of(rep->rrsets[0]);
	CHK(d->count == 1 && memcmp(d->rr_data[0]+2, zero16, 16) == 0,
		"hosts v4 only, AAAA ::");
	mkq(&q, "hosts6.test", T_AAAA);
	(void)qry(ab, "hosts6.test", T_AAAA, NULL, &m);
	rep = adblock_blocked_reply(ab, &q.qi, &m, region, 0);
	unit_assert(rep);
	d = rdata_of(rep->rrsets[0]);
	rd_aaaa("::1", want);
	CHK(d->count == 1 && memcmp(d->rr_data[0]+2, want, 16) == 0,
		"hosts AAAA ::1");
	mkq(&q, "hosts6.test", T_A);
	(void)qry(ab, "hosts6.test", T_A, NULL, &m);
	rep = adblock_blocked_reply(ab, &q.qi, &m, region, 0);
	unit_assert(rep);
	d = rdata_of(rep->rrsets[0]);
	CHK(d->count == 1 && memcmp(d->rr_data[0]+2, zero16, 4) == 0,
		"hosts v6 only, A 0.0.0.0");

	/* HTTPS: empty NOERROR, no SOA */
	mkq(&q, "blk.test", T_HTTPS);
	(void)qry(ab, "blk.test", T_HTTPS, NULL, &m);
	rep = adblock_blocked_reply(ab, &q.qi, &m, region, 0);
	unit_assert(rep);
	CHK(FLAGS_GET_RCODE(rep->flags) == LDNS_RCODE_NOERROR &&
		rep->rrset_count == 0 && rep->an_numrrsets == 0 &&
		rep->ns_numrrsets == 0, "HTTPS empty");

	/* other types: NODATA with an SOA, TTL and minimum the adblock-ttl */
	ab->ttl = 3600;
	mkq(&q, "blk.test", T_TXT);
	(void)qry(ab, "blk.test", T_TXT, NULL, &m);
	rep = adblock_blocked_reply(ab, &q.qi, &m, region, 0);
	unit_assert(rep);
	CHK(FLAGS_GET_RCODE(rep->flags) == LDNS_RCODE_NOERROR &&
		rep->an_numrrsets == 0 && rep->ns_numrrsets == 1 &&
		rep->rrset_count == 1, "NODATA counts");
	if(rep->rrset_count == 1) {
		struct ub_packed_rrset_key* k = rep->rrsets[0];
		uint8_t* rd;
		size_t rl;
		d = rdata_of(k);
		rd = d->rr_data[0] + 2;
		rl = d->rr_len[0] - 2;
		CHK(ntohs(k->rk.type) == LDNS_RR_TYPE_SOA,
			"NODATA SOA type");
		CHK(k->rk.dname_len == q.qi.qname_len && memcmp(k->rk.dname,
			q.qi.qname, q.qi.qname_len) == 0, "SOA owner qname");
		CHK(d->ttl == 3600 && d->rr_ttl[0] == 3600 && rep->ttl ==
			3600, "SOA ttl %d", (int)d->ttl);
		CHK(rl > 20 && sldns_read_uint32(rd + rl - 20) == 100500 &&
			sldns_read_uint32(rd + rl - 4) == 3600,
			"SOA serial and minimum");
	}
	mkq(&q, "hosts.test", T_MX);
	(void)qry(ab, "hosts.test", T_MX, NULL, &m);
	rep = adblock_blocked_reply(ab, &q.qi, &m, region, 0);
	unit_assert(rep);
	CHK(rep->an_numrrsets == 0 && rep->ns_numrrsets == 1,
		"hosts rule, MX: NODATA");
	adblock_delete(ab);

	/* NULL engine: default ttl */
	memset(&m, 0, sizeof(m));
	mkq(&q, "blk.test", T_A);
	rep = adblock_blocked_reply(NULL, &q.qi, &m, region, 0);
	unit_assert(rep);
	CHK(rdata_of(rep->rrsets[0])->ttl == 10, "NULL engine ttl");
	regional_destroy(region);
	GROUP_DONE();
}

/** the reply for a block found in the answer check: spec 2.4 says the
 * hosts rule addresses are only used for a hosts rule on the question
 * name of an A / AAAA query; a hosts rule on a CNAME target (checked as
 * CNAME) gives the null address */
static void
reply_hosts_ip_test(void)
{
	struct regional* region = regional_create();
	struct rb b;
	struct adblock* ab;
	struct adblock_match m;
	struct reply_info* rep, *br;
	struct tq q;
	uint8_t r1[300];
	size_t l1;
	static const uint8_t zero4[4] = {0};
	unit_show_feature("adblock blocked reply after answer check");
	unit_assert(region);
	ab = mk("127.0.0.1 cn.tracker.test\n");
	memset(&b, 0, sizeof(b)); b.region = region;
	l1 = rd_name("cn.tracker.test", r1);
	rb_add(&b, "www.x.test", T_CNAME, r1, l1, NULL, 0);
	rep = rb_done(&b);
	CHK(reply_blocked(ab, "www.x.test", T_A, rep, &m) == 1,
		"hosts rule on CNAME target blocks");
	mkq(&q, "www.x.test", T_A);
	br = adblock_blocked_reply(ab, &q.qi, &m, region, 0);
	unit_assert(br);
	/* a hosts rule on a CNAME target answers 0.0.0.0, not its
	 * address (spec 2.4 / 2.2: AGH matchHost with rrtype CNAME) */
	{
		uint8_t* a = rdata_of(br->rrsets[0])->rr_data[0]+2;
		CHK(rdata_of(br->rrsets[0])->count == 1 &&
			memcmp(a, zero4, 4) == 0, "A query blocked by a hosts "
			"rule on its CNAME target: got %u.%u.%u.%u (%u "
			"records), want 0.0.0.0", a[0], a[1], a[2], a[3],
			(unsigned)rdata_of(br->rrsets[0])->count);
	}
	adblock_delete(ab);
	regional_destroy(region);
	GROUP_DONE();
}

/** names under the zones of the config are never blocked */
static void
protect_test(void)
{
	struct config_file* cfg = config_create();
	struct adblock* ab;
	struct adblock_match m;
	unit_show_feature("adblock protected names");
	unit_assert(cfg);
	unit_assert(cfg_str2list_insert(&cfg->local_zones,
		strdup("Home.LAN."), strdup("static")));
	ab = mk("||lan^\n||example.net^\n/^1\\.2\\.3\\.4$/\n");
	unit_assert(adblock_apply_cfg(ab, cfg));
	CHK(qry(ab, "x.home.lan", T_A, NULL, &m) == adblock_none,
		"protected subname");
	CHK(qry(ab, "home.lan", T_A, NULL, &m) == adblock_none,
		"protected name");
	CHK(qry(ab, "xhome.lan", T_A, NULL, &m) == adblock_block,
		"not protected: xhome.lan");
	CHK(qry(ab, "example.net", T_A, NULL, &m) == adblock_block,
		"not protected: example.net");
	adblock_delete(ab);
	config_delete(cfg);
	GROUP_DONE();
}

/** misc engine behaviour */
static void
engine_test(void)
{
	struct adblock* ab;
	struct adblock_match m;
	struct tq q;
	struct adb_list* l;
	struct adblock_stats st, st2;
	const char* t = "! list\n||a.test^\n@@||b.a.test^\n0.0.0.0 h.test\n"
		"|start.test^\n*mid*.test^\n";
	size_t i;
	unit_show_feature("adblock engine");
	ab = mk("||e.test^\n");
	/* class CH, the root, no lists */
	mkq(&q, "e.test", T_A);
	q.qi.qclass = LDNS_RR_CLASS_CH;
	CHK(adblock_check_query(ab, &q.qi, NULL, 0, NULL, &m) == adblock_none,
		"class CH");
	CHK(qry(ab, ".", T_A, NULL, &m) == adblock_none, "root");
	CHK(qry(ab, "e.test.", T_A, NULL, &m) == adblock_block, "fqdn");
	CHK(strcmp(m.list, "t") == 0 && strcmp(m.what, "e.test") == 0,
		"match list %s what %s", m.list, m.what);
	CHK(adblock_check_query(NULL, &q.qi, NULL, 0, NULL, &m) ==
		adblock_none, "NULL engine");
	adblock_delete(ab);
	/* a list fed one byte at a time equals the whole */
	l = adb_list_create("p", 0);
	for(i = 0; i < strlen(t); i++)
		unit_assert(adb_list_feed(l, (const uint8_t*)t + i, 1));
	unit_assert(adb_list_finish(l, &st));
	adb_list_delete(parse_list("w", t, strlen(t), &st2));
	CHK(st.rules == st2.rules && st.hosts == st2.hosts && st.rules == 4 &&
		st.hosts == 1 && st.lines == st2.lines,
		"piecewise feed: rules %u/%u hosts %u/%u",
		(unsigned)st.rules, (unsigned)st2.rules, (unsigned)st.hosts,
		(unsigned)st2.hosts);
	CHK(adb_list_count(l) == 5, "count %u", (unsigned)adb_list_count(l));
	ab = adblock_create();
	unit_assert(adblock_set_list(ab, l, "p"));
	CHK(qry(ab, "x.mid1.test", T_A, NULL, &m) == adblock_block,
		"glob *mid*.test^");
	CHK(qry(ab, "b.a.test", T_A, NULL, &m) == adblock_allow, "exception");
	CHK(qry(ab, "h.test", T_A, NULL, &m) == adblock_block, "hosts");
	CHK(qry(ab, "x.start.test", T_A, NULL, &m) == adblock_none,
		"|start anchored");
	adblock_delete(ab);
	/* a name with escapes is matched in presentation format */
	ab = mk("||a\\.b.test^\n");
	CHK(qry(ab, "a\\.b.test", T_A, NULL, &m) == adblock_block,
		"escaped dot label");
	adblock_delete(ab);
	GROUP_DONE();
}

/** validate as a local (trusted) list instead of a downloaded one */
static int validate_trusted = 0;

/** validate a list text against an engine; @return 1 if accepted */
static int
validate_text(struct adblock* ab, const char* name, const char* text,
	size_t len, char* why, size_t whylen)
{
	/* a downloaded (untrusted) list, unless validate_trusted */
	struct adb_list* l = adb_list_create(name, !validate_trusted);
	int ok;
	unit_assert(l);
	(void)adb_list_feed(l, (const uint8_t*)text, len);
	(void)adb_list_finish(l, NULL);
	ok = adblock_validate_list(ab, l, why, whylen);
	adb_list_delete(l);
	return ok;
}

/** a list of n distinct ||name^ rules, malloced */
static char*
gen_rules(size_t n, const char* fmt)
{
	size_t i, sz = n * 64 + 64, p = 0;
	char* s = malloc(sz);
	unit_assert(s);
	p += (size_t)snprintf(s + p, sz - p, "! generated\n");
	for(i = 0; i < n; i++)
		p += (size_t)snprintf(s + p, sz - p, fmt, (unsigned)i);
	return s;
}

/** expect a list to be refused, with the reason containing a word */
#define REFUSED(ab, text, word) do { char why_[512]; \
	int ok_ = validate_text(ab, "t", text, strlen(text), why_, \
		sizeof(why_)); \
	CHK(!ok_ && strstr(why_, word) != NULL, "list [%.60s] must be " \
		"refused (%s): accepted %d, why: %s", text, word, ok_, why_); \
	} while(0)
/** expect a list to be accepted */
#define ACCEPTED(ab, text) do { char why_[512]; \
	int ok_ = validate_text(ab, "t", text, strlen(text), why_, \
		sizeof(why_)); \
	CHK(ok_, "list [%.60s] must be accepted: %s", text, why_); \
	} while(0)

/** adblock_validate_list: a broken or hostile list is refused */
static void
validate_test(void)
{
	struct adblock* ab;
	char* s;
	char why[512];
	struct adb_list* l;
	size_t i;
	int ok;
	unit_show_feature("adblock list validation");
	ab = adblock_create();
	/* a plain good list */
	ACCEPTED(NULL, "! good\n||ads.tracker.test^\n0.0.0.0 bad.test\n"
		"@@||fine.tracker.test^\n|start.test^\n");
	ACCEPTED(ab, "\xef\xbb\xbf! bom\n||ads.tracker.test^\n");
	/* content that is not a filter list */
	REFUSED(NULL, "<!DOCTYPE html>\n<html><body>login</body></html>\n",
		"HTML");
	REFUSED(NULL, "\n\n   <html>\n||a.test^\n", "HTML");
	REFUSED(NULL, "{\"error\": \"not found\"}\n", "JSON");
	REFUSED(NULL, "\t{\n\"rules\": []}\n", "JSON");
	{
		static const char nul[] = "||a.test^\n||b.\0test^\n";
		ok = validate_text(NULL, "t", nul, sizeof(nul) - 1, why,
			sizeof(why));
		CHK(!ok && strstr(why, "NUL"), "NUL refused: %d %s", ok, why);
	}
	REFUSED(NULL, "! only comments\n# and more\n\n", "no usable rule");
	REFUSED(NULL, "", "no usable rule");
	/* garbage: more than a quarter of the rule lines do not parse */
	REFUSED(NULL, "||a1.test^\n||a2.test^\n||a3.test^\n||a4.test^\n"
		"||a5.test^\n||x1.test^$nonsense\n||x2.test^$nonsense\n",
		"cannot be parsed");
	ACCEPTED(NULL, "||a1.test^\n||a2.test^\n||a3.test^\n||a4.test^\n"
		"||a5.test^\n||x1.test^$nonsense\n");
	/* the size of the list it replaces does not matter (a hostile list
	 * could otherwise pin itself, and a truncated download is refused
	 * by its framing) */
	s = gen_rules(100, "||r%u.tracker.test^\n");
	add_list(ab, "t", s);
	free(s);
	s = gen_rules(10, "||n%u.tracker.test^\n");
	ACCEPTED(ab, s);
	free(s);
	s = gen_rules(300, "||n%u.tracker.test^\n");
	/* another name has no old list to compare with */
	ok = validate_text(ab, "other", s, strlen(s), why, sizeof(why));
	CHK(ok, "other list name: %s", why);
	free(s);
	s = gen_rules(5, "||n%u.tracker.test^\n");
	ok = validate_text(ab, "other", s, strlen(s), why, sizeof(why));
	CHK(ok, "other list name, small: %s", why);
	free(s);
	/* the checks below are for a local (trusted) list, which keeps
	 * pattern and regex rules; a downloaded list drops those */
	validate_trusted = 1;
	/* scanned rules cost time on every query: capped */
	if(adb_regex_available()) {
		s = gen_rules(65, "/^rx%u\\.tracker\\.test$/\n");
		REFUSED(NULL, s, "65 regex");
		free(s);
		s = gen_rules(64, "/^rx%u\\.tracker\\.test$/\n");
		ACCEPTED(NULL, s);
		free(s);
	}
	s = gen_rules(5001, "|pt%u.tracker*.test^\n");
	REFUSED(NULL, s, "5001 pattern");
	free(s);
	s = gen_rules(5000, "|pt%u.tracker*.test^\n");
	ACCEPTED(NULL, s);
	free(s);
	/* a fully trusted list (trust: full, or a local list) is taken as
	 * it is: rules that block canaries do not refuse it */
	ACCEPTED(NULL, "||a.tracker.test^\n*$dnstype=A\n");
	ACCEPTED(NULL, "||a.tracker.test^\n||com^\n");
	ACCEPTED(NULL, "||a.tracker.test^\n.com^\n");
	ACCEPTED(NULL, "||a.tracker.test^\n0.0.0.0 example.com\n");
	ACCEPTED(NULL, "||a.tracker.test^\n||www.*.com^\n");
	if(adb_regex_available())
		ACCEPTED(NULL, "||a.tracker.test^\n/./\n");
	validate_trusted = 0;
	/* a partly trusted list: its broad patterns are dropped before,
	 * but a domain or hosts rule on a canary refuses the list */
	REFUSED(NULL, "||a.tracker.test^\n0.0.0.0 example.com\n",
		"it blocks");
	REFUSED(NULL, "||a.tracker.test^\nexample.org\n", "it blocks");
	REFUSED(NULL, "||a.tracker.test^\n||192.0.2.1^\n", "it blocks");
	REFUSED(NULL, "||a.tracker.test^\n@@||example.com^\n",
		"has an exception");
	/* and its broad patterns do not refuse it, they are dropped */
	ACCEPTED(NULL, "||a.tracker.test^\n||www.*.com^\n");
	ACCEPTED(NULL, "||a.tracker.test^\n.com^\n.com^$badfilter\n");
	if(adb_regex_available()) {
		ACCEPTED(NULL, "||a.tracker.test^\n/./\n");
		ACCEPTED(NULL, "||a.tracker.test^\n/^[a-z0-9]/\n");
		ACCEPTED(NULL, "||a.tracker.test^\n/\\.com$/\n");
		ACCEPTED(NULL, "||a.tracker.test^\n/^\\d+\\.\\d+/\n");
	}
	/* a downloaded list blocks and allows domains only: patterns,
	 * regex, restricted rules, whole top-level domains, public
	 * suffixes and partial addresses are dropped, so these lists are
	 * accepted and the dropped rules do nothing */
	{
		static const char* dropped[] = {
			"||a.tracker.test^\n*$dnstype=A\n",
			"||a.tracker.test^\n||com^\n",
			"||a.tracker.test^\n||co.uk^\n",
			"||a.tracker.test^\n||github.io^\n",
			"||a.tracker.test^\n||3.4^\n",
			"||a.tracker.test^\n.com^\n",
			"||a.tracker.test^\n.fi^\n",
			"||a.tracker.test^\n||www.*.com^\n",
			"||a.tracker.test^\n|2001:db8::1|\n",
			"||a.tracker.test^\n@@.top^\n",
			"||a.tracker.test^\n/./\n",
			"||a.tracker.test^\n/\\.[a-z]{6,}$/\n",
			"||a.tracker.test^\n$client=~192.0.2.1\n",
			"||a.tracker.test^\n*$denyallow=tracker.test\n",
			"||a.tracker.test^\n*$ctag=~dev\n",
			NULL};
		static const char* names[] = {"www.example.com", "yle.fi",
			"x.top", "bbc.co.uk", "user.github.io", "sub.3.4",
			"www.example.online", NULL};
		struct adblock_match m;
		struct adblock* dab;
		int k, j;
		for(k = 0; dropped[k]; k++) {
			struct adblock_stats dst;
			ACCEPTED(NULL, dropped[k]);
			dab = adblock_create();
			add_list_dl(dab, "dl", dropped[k], &dst);
			for(j = 0; names[j]; j++)
				CHK(qry(dab, names[j], T_A, "10.1.2.3", &m) ==
					adblock_none, "%s: %s not blocked",
					dropped[k], names[j]);
			CHK(qry(dab, "a.tracker.test", T_A, NULL, &m) ==
				adblock_block, "the domain rule still blocks");
			/* without PCRE2 a regex rule is not compilable
			 * instead */
			CHK(dst.skip_pattern + dst.skip_untrusted +
				dst.skip_tld + dst.skip_regex == 1, "%s: one rule "
				"dropped (%u %u %u %u)", dropped[k],
				(unsigned)dst.skip_pattern,
				(unsigned)dst.skip_untrusted,
				(unsigned)dst.skip_tld, (unsigned)dst.skip_regex);
			adblock_delete(dab);
		}
		/* trust: partial keeps narrow patterns and regex, drops the
		 * broad ones; domains drops them all; full keeps them all */
		{
			const char* narrow =
				"||ad*.tracker.test^\n"
				"||*-banner-*.example.net^\n"
				"|metrics-*.cdn.test^\n"
				"/^ads?[0-9]*\\.metrics\\.[a-z]+\\.com$/\n"
				"||www.*.com^\n" /* broad */
				".fi^\n" /* broad: every name under fi */
				"/\\.top$/\n"; /* broad: every name under top */
			int rx = adb_regex_available();
			struct adblock_stats dst;
			dab = adblock_create();
			add_list_trust(dab, "p", narrow, ADB_TRUST_PARTIAL, &dst);
			CHK(qry(dab, "ad7.tracker.test", T_A, NULL, &m) ==
				adblock_block, "partial: ||ad*.tracker.test^ kept");
			CHK(qry(dab, "x-banner-y.example.net", T_A, NULL, &m) ==
				adblock_block, "partial: banner pattern kept");
			CHK(qry(dab, "metrics-eu.cdn.test", T_A, NULL, &m) ==
				adblock_block, "partial: |metrics-* kept");
			if(rx)
				CHK(qry(dab, "ads12.metrics.shop.com", T_A, NULL,
					&m) == adblock_block, "partial: regex kept");
			CHK(qry(dab, "www.anything.com", T_A, NULL, &m) ==
				adblock_none, "partial: ||www.*.com^ dropped");
			CHK(qry(dab, "yle.fi", T_A, NULL, &m) == adblock_none,
				"partial: .fi^ dropped");
			CHK(qry(dab, "x.top", T_A, NULL, &m) == adblock_none,
				"partial: /\\.top$/ dropped");
			/* without PCRE2 the regex rules do not compile, they
			 * are counted as such and not as too broad */
			CHK(dst.skip_pattern == (size_t)(rx ? 3 : 2), "partial: "
				"broad ones dropped (%u)",
				(unsigned)dst.skip_pattern);
			adblock_delete(dab);

			dab = adblock_create();
			add_list_trust(dab, "d", narrow, ADB_TRUST_DOMAINS, &dst);
			CHK(qry(dab, "ad7.tracker.test", T_A, NULL, &m) ==
				adblock_none, "domains: patterns dropped");
			/* domains drops a regex before it is compiled, with or
			 * without PCRE2 */
			CHK(dst.skip_pattern == 7, "domains: all dropped (%u)",
				(unsigned)dst.skip_pattern);
			adblock_delete(dab);

			dab = adblock_create();
			add_list_trust(dab, "f", narrow, ADB_TRUST_FULL, &dst);
			CHK(qry(dab, "www.anything.com", T_A, NULL, &m) ==
				adblock_block, "full: ||www.*.com^ kept");
			CHK(qry(dab, "yle.fi", T_A, NULL, &m) == adblock_block,
				"full: .fi^ kept");
			CHK(dst.skip_pattern == 0, "full: none dropped (%u)",
				(unsigned)dst.skip_pattern);
			adblock_delete(dab);

			/* the same list gives the same rules every time */
			for(k = 0; k < 5; k++) {
				struct adblock_stats d2;
				dab = adblock_create();
				add_list_trust(dab, "p", narrow, ADB_TRUST_PARTIAL,
					&d2);
				CHK(d2.skip_pattern == (size_t)(rx ? 3 : 2) &&
					d2.patterns == 3, "partial is "
					"deterministic (%u %u)",
					(unsigned)d2.skip_pattern,
					(unsigned)d2.patterns);
				adblock_delete(dab);
			}
		}
		/* the drop decision depends on the rule only: the same list
		 * gives the same rules on every load (a rule that a random
		 * canary could match used to flap) */
		{
			const char* flap = "||keep.tracker.adtest^\n"
				"/^t\\d+\\./\n||ad.*^\n||px.*^\n||sb.*^\n"
				"/^ads?[0-9]*\\./\n||ad*.tracker.adtest^\n";
			struct adblock_stats first;
			int same = 1;
			for(k = 0; k < 300; k++) {
				struct adblock_stats d3;
				dab = adblock_create();
				add_list_trust(dab, "p", flap, ADB_TRUST_PARTIAL,
					&d3);
				if(k == 0)
					first = d3;
				else if(d3.skip_pattern != first.skip_pattern ||
					d3.patterns != first.patterns ||
					d3.regex != first.regex)
					same = 0;
				adblock_delete(dab);
			}
			CHK(same, "partial: the same rules on 300 loads");
		}
		/* over the number of pattern / regex rules that are checked:
		 * a list not fully trusted keeps the first ones and drops the
		 * rest, it is not refused */
		if(adb_regex_available()) {
			struct adblock_stats d4;
			char* t = gen_rules(80, "/^rx%u\\.tracker\\.adtest$/\n");
			char why2[256];
			struct adb_list* l2 = adb_list_create("c",
				ADB_TRUST_PARTIAL);
			unit_assert(l2);
			(void)adb_list_feed(l2, (const uint8_t*)t, strlen(t));
			(void)adb_list_finish(l2, &d4);
			CHK(adblock_validate_list(NULL, l2, why2, sizeof(why2)),
				"partial over the regex cap is accepted: %s", why2);
			CHK(d4.regex == 32 && d4.skip_cap == 48,
				"32 regex kept, 48 over the cap (%u %u)",
				(unsigned)d4.regex, (unsigned)d4.skip_cap);
			adb_list_delete(l2);
			l2 = adb_list_create("c", ADB_TRUST_FULL);
			unit_assert(l2);
			(void)adb_list_feed(l2, (const uint8_t*)t, strlen(t));
			(void)adb_list_finish(l2, NULL);
			CHK(!adblock_validate_list(NULL, l2, why2, sizeof(why2)),
				"full over the regex cap is refused");
			adb_list_delete(l2);
			free(t);
		}
		/* a regex that costs too much by its shape is not used from a
		 * list not fully trusted; a pattern with many wildcards
		 * neither */
		if(adb_regex_available()) {
			struct adblock_stats d6;
			dab = adblock_create();
			add_list_trust(dab, "c", "||keep.tracker.adtest^\n"
				"/[^!@X]{0,30}[^!@]{0,30}[^!@]{0,30}[!@]/\n"
				"/(a|aa)+$/\n/^([a-z0-9.-]+)+!$/\n"
				"||a^*^*^*^*^*^*^*^*^*b.adtest^\n"
				"/^ads?[0-9]*\\.tracker\\.adtest$/\n",
				ADB_TRUST_PARTIAL, &d6);
			CHK(d6.regex == 1 && d6.patterns == 0 && d6.skip_cap == 4,
				"costly regex and patterns dropped (%u %u %u)",
				(unsigned)d6.regex, (unsigned)d6.patterns,
				(unsigned)d6.skip_cap);
			CHK(qry(dab, "ads7.tracker.adtest", T_A, NULL, &m) ==
				adblock_block, "the cheap regex is kept");
			adblock_delete(dab);
		}
		/* $badfilter pattern rules are pattern rules: trust: domains
		 * drops them, partial probes them */
		{
			struct adblock_stats d5;
			dab = adblock_create();
			add_list(dab, "own", "||*-ads.example-adtest.org^\n");
			add_list_trust(dab, "dl", "||narrow.blocked.adtest^\n"
				"||*-ads.example-adtest.org^$badfilter\n"
				"||*$badfilter\n", ADB_TRUST_DOMAINS, &d5);
			CHK(qry(dab, "x-ads.example-adtest.org", T_A, NULL, &m) ==
				adblock_block, "domains: a pattern $badfilter from "
				"a download does not cancel the operator's rule");
			CHK(d5.skip_pattern == 2 || d5.skip_pattern + d5.skip_tld
				+ d5.skip_invalid >= 2, "domains: both dropped (%u)",
				(unsigned)d5.skip_pattern);
			adblock_delete(dab);
			dab = adblock_create();
			add_list(dab, "own", "||*-ads.example-adtest.org^\n");
			add_list_trust(dab, "dl", "||narrow.blocked.adtest^\n"
				"||*$badfilter\n", ADB_TRUST_PARTIAL, &d5);
			CHK(qry(dab, "x-ads.example-adtest.org", T_A, NULL, &m) ==
				adblock_block, "partial: a broad $badfilter is "
				"dropped");
			adblock_delete(dab);
		}
		/* an IPv4 address rule is kept */
		dab = adblock_create();
		add_list_dl(dab, "dl", "||192.0.2.77^\n", NULL);
		CHK(qry(dab, "192.0.2.77", T_A, NULL, &m) == adblock_block,
			"an IPv4 address rule from a download is kept");
		adblock_delete(dab);
	}
	/* refused before anything else: too many lines, too large */
	{
		size_t n = 4000001;
		char* nl = malloc(n);
		unit_assert(nl);
		memset(nl, '\n', n);
		l = adb_list_create("t", 1);
		(void)adb_list_feed(l, (uint8_t*)"||a.tracker.test^\n", 18);
		(void)adb_list_feed(l, (uint8_t*)nl, n);
		(void)adb_list_finish(l, NULL);
		ok = adblock_validate_list(NULL, l, why, sizeof(why));
		CHK(!ok && strstr(why, "too many lines"),
			"too many lines: %d %s", ok, why);
		adb_list_delete(l);
		free(nl);
	}
	{
		size_t piece = 1024*1024, fed = 0;
		char* big = malloc(piece);
		unit_assert(big);
		memset(big, ' ', piece);
		for(i = 1023; i < piece; i += 1024)
			big[i] = '\n';
		l = adb_list_create("t", 1);
		(void)adb_list_feed(l, (uint8_t*)"||a.tracker.test^\n", 18);
		while(fed <= (size_t)64*1024*1024) {
			(void)adb_list_feed(l, (uint8_t*)big, piece);
			fed += piece;
		}
		(void)adb_list_finish(l, NULL);
		ok = adblock_validate_list(NULL, l, why, sizeof(why));
		CHK(!ok && strstr(why, "size limit"), "too large: %d %s", ok,
			why);
		adb_list_delete(l);
		free(big);
	}
	adblock_delete(ab);
	GROUP_DONE();
}

/** validation gaps: lists that pass validation but would break
 * resolution for the clients or neuter the other lists. Each is a
 * finding, kept disabled until the validator refuses it. */
static void
validate_gaps_test(void)
{
	struct adblock* ab;
	struct adblock_match m;
	struct adblock_stats st;
	struct adb_list* l;
	const char* html = "! comment\n<html>\n<head><title>Error</title>"
		"</head>\n<body>blocked</body>\n</html>\n";
	unit_show_feature("adblock list validation gaps");
	/* what the lists below do to real queries, when loaded */
	ab = mk("*$client=0.0.0.0/0|::/0\n");
	CHK(qry(ab, "www.example.com", T_A, "203.0.113.5", &m) ==
		adblock_block && qry(ab, "www.example.com", T_A,
		"2001:db8::5", &m) == adblock_block,
		"*$client=0.0.0.0/0|::/0 blocks every client");
	adblock_delete(ab);
	ab = mk("*$dnstype=MX\n");
	CHK(qry(ab, "example.com", T_MX, NULL, &m) == adblock_block,
		"*$dnstype=MX blocks every MX query");
	adblock_delete(ab);
	ab = mk("||arpa^\n");
	CHK(qry(ab, "1.2.0.192.in-addr.arpa", LDNS_RR_TYPE_PTR, NULL, &m) ==
		adblock_block, "||arpa^ blocks every reverse lookup");
	adblock_delete(ab);
	ab = adblock_create();
	add_list(ab, "blocks", "||ads.tracker.test^\n");
	add_list(ab, "hostile", "@@||test^$important\n");
	CHK(qry(ab, "ads.tracker.test", T_A, NULL, &m) == adblock_allow,
		"an exception-only list turns off the blocks of other lists");
	adblock_delete(ab);
	l = parse_list("h", html, strlen(html), &st);
	CHK(st.rules + st.hosts > 0, "an HTML page after a comment parses "
		"to %u rules", (unsigned)(st.rules + st.hosts));
	adb_list_delete(l);
	/* a downloaded list cannot restrict a rule to clients or types:
	 * such a rule is how a hacked list would block everything for some
	 * clients or types while passing the canaries; it is dropped */
	{
		struct adblock_stats dst;
		static const char* restricted[] = {
			"||a.tracker.test^\n*$client=0.0.0.0/0|::/0\n",
			"||a.tracker.test^\n||com^$client=0.0.0.0/0\n",
			"||a.tracker.test^\n*$dnstype=MX\n",
			"||a.tracker.test^\n*$dnstype=~A|~AAAA|~HTTPS|~TXT|"
				"~CNAME\n",
			"||a.tracker.test^\n*$denyallow=com|net|org|io|de|"
				"ru|co.uk|xyz|info|cn|app|dev\n",
			NULL};
		int k;
		for(k = 0; restricted[k]; k++) {
			ACCEPTED(NULL, restricted[k]);
			ab = adblock_create();
			add_list_dl(ab, "dl", restricted[k], &dst);
			CHK(dst.skip_untrusted == 1, "restricted rule dropped "
				"from a download: %s (%u)", restricted[k],
				(unsigned)dst.skip_untrusted);
			CHK(qry(ab, "www.example.net", T_MX, "10.1.2.3", &m) ==
				adblock_none, "not blocked: %s", restricted[k]);
			CHK(qry(ab, "a.tracker.test", T_A, "10.1.2.3", &m) ==
				adblock_block, "the plain rule still blocks");
			adblock_delete(ab);
		}
	}
	/* a downloaded list cannot block a whole top-level domain (also
	 * one outside the canaries); the rule is dropped */
	{
		struct adblock_stats dst;
		ACCEPTED(NULL, "||a.tracker.test^\n||arpa^\n||me^\n");
		ab = adblock_create();
		add_list_dl(ab, "dl", "||a.tracker.test^\n||arpa^\n||me^\n"
			"0.0.0.0 localhost\n", &dst);
		CHK(dst.skip_tld == 3, "TLD rules dropped: %u",
			(unsigned)dst.skip_tld);
		CHK(qry(ab, "4.3.2.1.in-addr.arpa", LDNS_RR_TYPE_PTR, NULL, &m) ==
			adblock_none, "arpa not blocked");
		CHK(qry(ab, "about.me", T_A, NULL, &m) == adblock_none,
			"me not blocked");
		adblock_delete(ab);
	}
	/* a downloaded hosts line blocks, it does not redirect */
	{
		struct adblock_stats dst;
		ab = adblock_create();
		add_list_dl(ab, "dl", "1.2.3.4 www.bank.test\n"
			"127.0.0.1 ads.tracker.test\n", &dst);
		CHK(dst.hosts_rewritten == 1, "hosts address rewritten: %u",
			(unsigned)dst.hosts_rewritten);
		CHK(qry(ab, "www.bank.test", T_A, NULL, &m) == adblock_block &&
			m.nv4 == 1 && memcmp(m.v4[0], "\0\0\0\0", 4) == 0,
			"answer 0.0.0.0, not the list's address");
		CHK(qry(ab, "ads.tracker.test", T_A, NULL, &m) ==
			adblock_block && m.nv4 == 1 && m.v4[0][0] == 127,
			"127.0.0.1 is kept");
		adblock_delete(ab);
	}
	/* an HTML page is refused, also after a BOM or a comment line */
	REFUSED(NULL, "\xef\xbb\xbf<!DOCTYPE html>\n<html>\n<body>\n<p>login"
		"</p>\n</body>\n</html>\n", "HTML");
	REFUSED(NULL, "! comment\n<html>\n<head><title>Error</title></head>"
		"\n<body>blocked</body>\n</html>\n", "cannot be parsed");
	/* exceptions for everything: the TLD ones are dropped, and one
	 * that lets random names through is refused */
	REFUSED(NULL, "@@||com^$important\n@@||net^$important\n",
		"no usable rule");
	/* a broad regex exception from a download is dropped; a fully
	 * trusted list keeps it, the operator's choice */
	ACCEPTED(NULL, "||a.tracker.test^\n@@/./$important\n");
	validate_trusted = 1;
	ACCEPTED(NULL, "||a.tracker.test^\n@@/./$important\n");
	validate_trusted = 0;
	GROUP_DONE();
}

/** time n queries of a name; @return ms per query */
static double
time_query(struct adblock* ab, const char* name, int n)
{
	struct timeval t0, t1;
	struct adblock_match m;
	int i;
	gettimeofday(&t0, NULL);
	for(i = 0; i < n; i++)
		(void)qry(ab, name, T_A, NULL, &m);
	gettimeofday(&t1, NULL);
	return ((t1.tv_sec - t0.tv_sec)*1000.0 +
		(t1.tv_usec - t0.tv_usec)/1000.0) / n;
}

/** rules measured for the cost; the result is scaled to the caps of the
 * validation (5000 scanned patterns, 64 regex rules) */
#define COST_N 200

/** a list at the caps of the validation must not make a query slow;
 * the times are printed, and only checked with UNITADBLOCK_TIMING set
 * (they depend on the machine: an emulated or instrumented build is many
 * times slower) */
static void
cost_test(void)
{
	int timing = (getenv("UNITADBLOCK_TIMING") != NULL);
	struct adblock* ab;
	char* s;
	char why[512];
	char name[256];
	double ms, cap;
	int ok;
	unit_show_feature("adblock cost of a query at the caps");
	/* pattern and regex rules are in local lists only */
	validate_trusted = 1;
	/* a long name: four labels of 62 'a' */
	memset(name, 'a', 251);
	name[62] = name[125] = name[188] = '.';
	name[251] = 0;
	/* star-heavy patterns: validation takes 5000 of them */
	s = gen_rules(5000, "a*a*a*a*a*a*a*a*aaaaaaaaaaaaaaaaaab%u\n");
	ok = validate_text(NULL, "t", s, strlen(s), why, sizeof(why));
	CHK(ok, "5000 star patterns are within the caps: %s", why);
	free(s);
	s = gen_rules(COST_N, "a*a*a*a*a*a*a*a*aaaaaaaaaaaaaaaaaab%u\n");
	ab = mk(s);
	free(s);
	ms = time_query(ab, name, 3);
	cap = ms * 5000.0 / COST_N;
	printf("adblock cost: %d star patterns, %d-char name: %.2f ms per "
		"query, %.0f ms at the cap of 5000 (accepted %d)\n", COST_N,
		(int)strlen(name), ms, cap, ok);
	ms = time_query(ab, "ads.aaaaaaaaaaaa.example.com", 3);
	printf("adblock cost: %d star patterns, short name: %.3f ms per "
		"query, %.1f ms at the cap\n", COST_N, ms,
		ms * 5000.0 / COST_N);
	if(timing)
		CHK(cap < 50.0, "star patterns at the cap: %.1f ms per query",
			cap);
	adblock_delete(ab);
	if(adb_regex_available()) {
		/* "?" means no shortcut, so every regex runs */
		/* too many, and they backtrack to the limit on a crafted
		 * name: refused either way */
		s = gen_rules(1000, "/^(a|aa)+(a|aa)+x?%u$/\n");
		ok = validate_text(NULL, "t", s, strlen(s), why, sizeof(why));
		CHK(!ok, "1000 backtracking regexes are refused: %s", why);
		free(s);
		s = gen_rules(10, "/^(a|aa)+(a|aa)+x?%u$/\n");
		ok = validate_text(NULL, "t", s, strlen(s), why, sizeof(why));
		CHK(!ok && strstr(why, "backtracks"), "a backtracking regex "
			"is refused: %s", why);
		free(s);
		s = gen_rules(COST_N, "/^(a|aa)+(a|aa)+x?%u$/\n");
		ab = mk(s);
		free(s);
		ms = time_query(ab, name, 3);
		cap = ms * 64.0 / COST_N;
		printf("adblock cost: %d backtracking regexes, %d-char name: "
			"%.2f ms per query, %.1f ms at the cap of 64 (such a "
			"list is refused)\n", COST_N, (int)strlen(name), ms,
			cap);
		if(timing)
			CHK(cap < 50.0, "regexes at the cap: %.1f ms per query",
				cap);
		adblock_delete(ab);
	}
	validate_trusted = 0;
	GROUP_DONE();
}

/** tokens that hostile lines are made of */
static const char* fuzz_tok[] = {"||", "|", "@@", "^", "*", "/", ".", "$",
	",", "=", "~", "-", "_", "#", "##", "#@#", "!", " ", "\t", "\\",
	"\"", "'", "a", "ads", "x.test", "example.com", "com", "0.0.0.0",
	"127.0.0.1", "::", "2001:db8::1", "192.0.2.1", "important",
	"badfilter", "dnstype=", "A", "AAAA", "~MX", "TYPE65", "client=",
	"10.0.0.0/8", "::/0", "'laptop'", "denyallow=", "x.*", "ctag=",
	"~dev", "dnsrewrite=", "third-party", "script", "~image",
	"document", "domain=", "match-case", "(", ")", "[", "]", "{", "}",
	"?", "+", "(?=", "(?<!", "\\1", "\\d", "\\b", "{1,3}", "{,2}",
	"a++", "(a|aa)+", "[a-z]", "[[:digit:]]", "$", "|", "replace=",
	"/*", "\r", "\xef\xbb\xbf", "\xff", "\x01", "%", ":", "<", "{",
	NULL};

/** fixed-seed hostile input: no crash, no hang */
static void
fuzz_test(void)
{
	uint32_t seed = 12345;
	size_t i, k, len, ntok = 0;
	char* buf;
	char why[512];
	struct adblock_stats st;
	unit_show_feature("adblock hostile input");
	while(fuzz_tok[ntok])
		ntok++;
	buf = malloc(200000);
	unit_assert(buf);
	for(k = 0; k < 20; k++) {
		struct adb_list* l = adb_list_create("f", (int)(k % 2));
		struct adblock* ab = adblock_create();
		struct adblock_match m;
		size_t piece = 1 + (k * 7) % 13, p;
		memcpy(buf, "! fuzz\n", 7);
		len = 7;
		/* lines of 1 to 12 tokens */
		while(len < 150000) {
			size_t n, t;
			seed = seed * 1103515245 + 12345;
			n = 1 + (seed >> 16) % 12;
			/* every fourth line a /regex/, perhaps with options */
			if(((seed >> 8) & 3) == 0)
				buf[len++] = '/';
			for(t = 0; t < n; t++) {
				const char* w;
				seed = seed * 1103515245 + 12345;
				w = fuzz_tok[(seed >> 16) % ntok];
				memcpy(buf + len, w, strlen(w));
				len += strlen(w);
			}
			if(((seed >> 8) & 3) == 0 && buf[len-1] != '/')
				buf[len++] = '/';
			buf[len++] = '\n';
		}
		/* lines at the line limit: 4095, 4096, 4097 bytes */
		for(i = 0; i < 3; i++) {
			size_t ll = ADBLOCK_MAX_LINE - 1 + i;
			buf[len++] = '|';
			buf[len++] = '|';
			memset(buf + len, 'a', ll - 3);
			len += ll - 3;
			buf[len++] = '^';
			buf[len++] = '\n';
		}
		for(p = 0; p < len; p += piece)
			(void)adb_list_feed(l, (uint8_t*)buf + p,
				len - p < piece ? len - p : piece);
		(void)adb_list_finish(l, &st);
		(void)adblock_validate_list(ab, l, why, sizeof(why));
		unit_assert(adblock_set_list(ab, l, "f"));
		(void)qry(ab, "a.b.test", T_A, NULL, &m);
		(void)qry(ab, "ads.x.test", T_AAAA, "192.0.2.1", &m);
		(void)qry(ab, "x", T_HTTPS, "2001:db8::1", &m);
		(void)qry(ab, "example.com", T_MX, "10.1.1.1", &m);
		(void)qry(ab, "192.0.2.1", T_TXT, NULL, &m);
		if(k == 0) {
			printf("adblock hostile input: %u lines, %u rules, %u "
				"hosts, %u regex, %u invalid, %u modifier, %u "
				"unsupported, %u bad regex, %u long\n",
				(unsigned)st.lines, (unsigned)st.rules,
				(unsigned)st.hosts, (unsigned)st.regex,
				(unsigned)st.skip_invalid,
				(unsigned)st.skip_modifier,
				(unsigned)st.skip_unsupported,
				(unsigned)st.skip_regex,
				(unsigned)st.skip_long);
			CHK(st.skip_long == 1, "lines over the limit: %u",
				(unsigned)st.skip_long);
		}
		adblock_delete(ab);
	}
	free(buf);
	GROUP_DONE();
}

/** a real filter list (UNITADBLOCK_LIST) is accepted */
static void
real_list_test(void)
{
	const char* fn = getenv("UNITADBLOCK_LIST");
	FILE* f;
	struct adb_list* l;
	struct adblock_stats st;
	uint8_t buf[65536];
	size_t n;
	char why[512];
	int ok;
	unit_show_feature("adblock real list");
	if(!fn) {
		printf("adblock real list test SKIPPED: set UNITADBLOCK_LIST "
			"to a filter list file\n");
		return;
	}
	f = fopen(fn, "rb");
	CHK(f != NULL, "cannot open %s", fn);
	if(!f) {
		GROUP_DONE();
		return;
	}
	l = adb_list_create("real", 1);
	while((n = fread(buf, 1, sizeof(buf), f)) > 0)
		unit_assert(adb_list_feed(l, buf, n));
	fclose(f);
	unit_assert(adb_list_finish(l, &st));
	ok = adblock_validate_list(NULL, l, why, sizeof(why));
	printf("adblock real list %s: %u lines, %u hosts, %u rules (%u "
		"domain, %u patterns, %u regex), accepted %d %s\n", fn,
		(unsigned)st.lines, (unsigned)st.hosts, (unsigned)st.rules,
		(unsigned)st.domain, (unsigned)st.patterns,
		(unsigned)st.regex, ok, why);
	CHK(ok, "real list refused: %s", why);
	if(ok) {
		struct adblock* ab = adblock_create();
		struct adblock_match m;
		double ms;
		unit_assert(adblock_set_list(ab, l, "real"));
		l = NULL;
		CHK(qry(ab, "doubleclick.net", T_A, NULL, &m) ==
			adblock_block, "real list blocks doubleclick.net");
		CHK(qry(ab, "example.com", T_A, NULL, &m) != adblock_block,
			"real list does not block example.com");
		ms = time_query(ab, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
			"aaaaaaaaaaaaaaaaaaaa.aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
			"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.aaaaaaaaaaaaaaaaaaaaaaa"
			"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.com", 20);
		printf("adblock real list: %.3f ms per query (long name)\n",
			ms);
		ms = time_query(ab, "www.example.com", 200);
		printf("adblock real list: %.3f ms per query (short name)\n",
			ms);
		adblock_delete(ab);
	}
	adb_list_delete(l);
	GROUP_DONE();
}

void
adblock_test(void)
{
	int start = testcount;
	unit_show_func("adblock/adblock.c", "adblock engine");
	worked_examples_test();
	priority_test();
	badfilter_test();
	hosts_test();
	modifiers_test();
	regex_test();
	reply_check_test();
	blocked_reply_test();
	reply_hosts_ip_test();
	protect_test();
	engine_test();
	validate_test();
	validate_gaps_test();
	cost_test();
	fuzz_test();
	real_list_test();
	printf("adblock: %d checks ok\n", testcount - start);
}
