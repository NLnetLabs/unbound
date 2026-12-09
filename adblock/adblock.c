/*
 * adblock/adblock.c - built-in blocking with AdGuard / Adblock filter lists.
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
 * The rule semantics follow AdGuard's DNS filtering (urlfilter v0.23.4
 * with AdGuard Home v1.0.2), see the spec this was written from:
 *
 * - A line is trimmed; empty, "!" and "#" lines are comments, cosmetic
 *   (browser) rules are ignored. A line is first tried as a hosts rule
 *   ("IP name..." or a lone valid domain name, exact match, the names
 *   compared case-sensitively with the lowercased query), else as a
 *   network rule.
 * - A network rule's pattern matches the query name H (lowercased, in
 *   presentation format, without the trailing dot), or "http://" + H for
 *   patterns that start with "||", "http://", "https://" or "://", or
 *   start with "/" and end with ".". "||" matches at the start of H or
 *   after a dot that only [a-z0-9_.-] precede; "|" anchors the start, a
 *   trailing "|" the end; "^" is one character outside [ a-z0-9.%_-] or
 *   the end; "*" is any run of characters. Matching is case-insensitive.
 *   "||name^" rules are found by looking up the suffixes of H; the other
 *   patterns are scanned; /regex/ rules use PCRE2 (RE2 syntax only) with
 *   AdGuard's regex shortcut pre-check, which can make a regex miss.
 * - Of the matching network rules, after $badfilter: an $important
 *   exception allows, else an $important block blocks, else an exception
 *   allows, else a block blocks; else hosts rules block.
 * - An answer is checked by its CNAME targets, A / AAAA addresses (as
 *   text, an IPv4-mapped IPv6 address as dotted IPv4) and HTTPS address
 *   hints, with the record type for $dnstype, unless an exception
 *   matched the query name.
 *
 * Validation of a list before it is used (adblock_validate_list), so a
 * hacked or broken list source cannot break resolution: refused are
 * lists over ADB_MAX_BYTES or ADB_MAX_LINES, content that is HTML, JSON
 * or has NUL bytes, lists where more than ADB_MAX_GARBAGE of the rule
 * lines cannot be parsed, lists without a rule, lists with more than
 * ADB_MAX_SCAN scanned or ADB_MAX_REGEX regex rules (they cost time on
 * every query) or a regex rule that backtracks to its limit on crafted
 * names, and (for a list not fully trusted) lists that
 * block any canary: random names under common top-level domains,
 * example.com/net/org, and documentation addresses (as answers), for the
 * types A, AAAA, HTTPS, TXT and as CNAME targets. A rule like "*", "/./",
 * "||com^" or "*$dnstype=A" blocks a canary.
 *
 * Trust (enum adb_trust, the trust: option of a list with a url): full
 * takes the list as a local one. Partial answers 0.0.0.0 / :: for hosts
 * addresses other than those and loopback, and drops rules restricted to
 * clients or types, rules on a whole top-level domain or public suffix,
 * and pattern and regex rules that are too broad: those that match a probe name (a fixed
 * pseudo-random set of names under many top-level domains and public
 * suffixes, common service names, long, deep and reverse names, an
 * address in every public IPv4 /8 and IPv6 /12, the list's canary
 * names, and random names under every top-level domain or public suffix
 * the rule spells out after a '.'). Domains also drops every pattern and
 * regex rule.
 */
#include "config.h"
#include <ctype.h>
#ifdef HAVE_SYS_SOCKET_H
#include <sys/socket.h>
#endif
#ifdef HAVE_NETINET_IN_H
#include <netinet/in.h>
#endif
#ifdef HAVE_ARPA_INET_H
#include <arpa/inet.h>
#endif
#include "adblock/adblock.h"
#include "adblock/adb_regex.h"
#include "util/log.h"
#include "util/regional.h"
#include "services/localzone.h"
#include "services/view.h"
#include "iterator/iter_fwd.h"
#include "iterator/iter_hints.h"
#include "iterator/iter_delegpt.h"
#include "util/storage/dnstree.h"
#include "util/config_file.h"
#include "util/net_help.h"
#include "util/data/msgreply.h"
#include "util/data/packed_rrset.h"
#include "util/data/dname.h"
#include "util/siphash.h"
#include "sldns/rrdef.h"
#include "sldns/wire2str.h"
#include "sldns/sbuffer.h"
#include "sldns/pkthdr.h"

/** largest list taken, bytes */
#define ADB_MAX_BYTES ADBLOCK_MAX_BYTES
/** most lines taken */
#define ADB_MAX_LINES 2000000
/** most rules (network and hosts) */
#define ADB_MAX_RULES 1000000
/** most scanned (non-domain) network rules, they cost time per query */
#define ADB_MAX_SCAN 5000
/** most regex rules */
#define ADB_MAX_REGEX 64
/** largest share of rule lines that may fail to parse */
#define ADB_MAX_GARBAGE 0.25
/** most matching network rules kept for one name (for $badfilter) */
#define ADB_MAX_MATCHED 256
/** longest name in presentation format, with \DDD escapes */
#define ADB_MAX_NAME 1100
/** number of canary names under common top-level domains */
#define ADB_NCANARY 40
/** width of a canary or probe name */
#define ADB_PROBE_W 256
/** random probe names, for the breadth of downloaded patterns */
#define ADB_PROBE_RANDOM 1200
/** at most this many suffixes of a rule get their own probes */
#define ADB_PROBE_MAX_SUFFIX 16
/** a list not fully trusted: pattern lines examined (probed) at most; the
 * rest are dropped without the cost of probing them */
#define ADB_EXAMINE_SCAN (ADB_MAX_SCAN + ADB_MAX_SCAN/5)
/** a list not fully trusted: regex lines examined (compiled, probed) at
 * most */
#define ADB_EXAMINE_REGEX (2*ADB_MAX_REGEX)
/** PCRE2 match limit while probing; a regex that needs more on a probe
 * name is dropped. As the limit for queries, so that the static cost
 * estimate, not the PCRE2 build (JIT or not), decides */
#define ADB_PROBE_MATCH_LIMIT ADB_REGEX_MATCH_LIMIT
/** a list not fully trusted: kept pattern and regex rules at most */
#define ADB_PARTIAL_SCAN 2000
#define ADB_PARTIAL_REGEX 32
/** a list not fully trusted: a pattern rule with more '*' and '^' than
 * this, or a longer one, is not used (each costs on every query) */
#define ADB_PARTIAL_WILD 8
#define ADB_PARTIAL_PATLEN 255
/** a list not fully trusted: the most a regex rule may cost, by its
 * static estimate (ab_rx_cost), in steps on a name of 253 characters
 * (about 12 ns a step), and the most all its kept regex rules may cost
 * together. A regex with a required literal of 4 or more characters is
 * only run on names that have it, it counts a quarter */
#define ADB_PARTIAL_RXCOST 100000.0
#define ADB_PARTIAL_RXBUDGET 200000.0

/* network rule flags */
/** exception (@@) */
#define R_ALLOW		0x0001
/** $important */
#define R_IMPORTANT	0x0002
/** $badfilter */
#define R_BADFILTER	0x0004
/** found by domain lookup: "||body^" (or "||body^|" with R_END) */
#define R_DOMAIN	0x0008
/** a /regex/ rule */
#define R_REGEX		0x0010
/** matches every name ("||", "|", "*" or empty, with a restriction) */
#define R_MATCHALL	0x0020
/** subject is "http://" + H */
#define R_URL		0x0040
/** "||" anchor */
#define R_DOUBLE	0x0080
/** "|" anchor at the start */
#define R_START		0x0100
/** "|" anchor at the end */
#define R_END		0x0200

/** restrictions of a network rule */
struct adb_opts {
	/** $dnstype permitted types */
	uint16_t* dt_perm;
	/** number */
	size_t n_dt_perm;
	/** $dnstype restricted (~) types */
	uint16_t* dt_rest;
	/** number */
	size_t n_dt_rest;
	/** $denyallow names, as written */
	char** deny;
	/** number */
	size_t ndeny;
	/** $client permitted addresses */
	struct adb_cidr* cl_perm;
	/** number */
	size_t n_cl_perm;
	/** $client restricted (~) addresses */
	struct adb_cidr* cl_rest;
	/** number */
	size_t n_cl_rest;
	/** $client permitted names; a name never matches a client here (a
	 * client has no name, AdGuard Home sees it as "", and an empty name
	 * is not valid) */
	size_t n_name_perm;
	/** has a restriction ($dnstype, $denyallow, $client, $ctag) */
	int restricted;
	/** canonical text of what $badfilter compares besides the pattern:
	 * content types, $client and $ctag; NULL when empty */
	char* canon;
};

/** an address range for $client */
struct adb_cidr {
	/** AF_INET or AF_INET6 */
	int af;
	/** address */
	uint8_t a[16];
	/** prefix length */
	int bits;
};

/** a network rule */
struct adb_rule {
	/** next in hash bucket (domain rules) or in the parse list */
	struct adb_rule* next;
	/** R_ flags */
	uint32_t flags;
	/** restrictions, or NULL */
	struct adb_opts* opts;
	/** compiled regex, R_REGEX */
	struct adb_regex* re;
	/** the rule as written; allocated with the struct */
	char* line;
	/** the pattern, case kept, after the "/ *" normalisation; for
	 * $badfilter; allocated with the struct */
	char* pattern;
	/** lowercase: the domain (R_DOMAIN), the glob body after the
	 * anchors (scanned), or the shortcut (R_REGEX, may be ""); allocated
	 * with the struct */
	char* body;
	/** length of body */
	size_t bodylen;
	/** the shortest literal a scanned pattern needs in its subject, or
	 * NULL; points into body (not terminated), shortlen long */
	const char* lit;
	/** length of lit */
	size_t litlen;
	/** a regex limit hit was logged */
	int limit_logged;
};

/** a hosts rule entry: one name of one hosts line */
struct adb_host {
	/** next in bucket or parse list */
	struct adb_host* next;
	/** AF_INET or AF_INET6 */
	int af;
	/** the address */
	uint8_t ip[16];
	/** the name as written; allocated with the struct */
	char* name;
	/** its length */
	size_t len;
};

/** a parsed list */
struct adb_list {
	/** name, for the log */
	char* name;
	/** canary names (random labels under common top-level domains),
	 * made with the list: validation refuses a list that blocks one,
	 * and a pattern or regex of a downloaded list that matches one is
	 * dropped first */
	char canary[ADB_NCANARY][ADB_PROBE_W];
	/** probe names for the breadth of the patterns of a downloaded
	 * list, nprobe of ADB_PROBE_W each; made when first needed, freed
	 * when the list is finished */
	char* probe;
	/** number of probes, and room for */
	size_t nprobe, probe_cap;
	/** for each probe: it is an address text */
	uint8_t* probe_ip;
	/** regex scratch for the probes */
	struct adb_regex_scratch* probe_sc;
	/** counts */
	struct adblock_stats st;
	/** the line being read */
	char line[ADBLOCK_MAX_LINE+1];
	/** its length */
	size_t linelen;
	/** the line is too long */
	int toolong;
	/** the content has been seen to start (non-blank byte seen) */
	int started;
	/** the list is refused already, why */
	char refused[128];
	/** rule lines that could not be parsed */
	size_t garbage;
	/** a downloaded list not fully trusted: no restricted rules, hosts
	 * lines block only, no rules on a whole top-level domain, no
	 * pattern or regex rules that are too broad */
	int untrusted;
	/** trust: domains, no pattern or regex rules at all */
	int domains_only;
	/** pattern and regex lines examined (not fully trusted list) */
	size_t examined_scan, examined_regex;
	/** the estimated cost of the kept regex rules, and of the one being
	 * read (not fully trusted list) */
	double rx_used, rx_cost;
	/** malloc failed */
	int nomem;
	/** finished */
	int finished;
	/** hash key */
	uint8_t key[16];
	/** domain rules, parse list (until finish) */
	struct adb_rule* dparse;
	/** number of domain rules */
	size_t ndomain;
	/** domain rule buckets */
	struct adb_rule** dbuckets;
	/** bucket mask */
	uint32_t dmask;
	/** scanned rules (patterns, regex, match-all) */
	struct adb_rule** scan;
	/** number */
	size_t nscan;
	/** allocated */
	size_t cscan;
	/** hosts entries, parse list (until finish) */
	struct adb_host* hparse;
	/** number */
	size_t nhost;
	/** hosts buckets */
	struct adb_host** hbuckets;
	/** mask */
	uint32_t hmask;
};

/** what a name is checked as */
struct adb_ctx {
	/** the subject H, lowercase, no trailing dot */
	const char* h;
	/** its length */
	size_t hlen;
	/** "http://" + H */
	const char* url;
	/** its length */
	size_t urllen;
	/** H is an IP address text (an answer address) */
	int is_ip;
	/** type for $dnstype: qtype, or the record type of an answer */
	uint16_t type;
	/** client address or NULL */
	struct sockaddr_storage* client;
	/** its length */
	socklen_t clientlen;
	/** regex scratch */
	struct adb_regex_scratch** sc;
	/** validation: $badfilter cancels nothing, so that a list cannot
	 * hide a rule from the checks with a $badfilter that another
	 * matching $badfilter undoes at query time */
	int nobadfilter;
};

/** a matching rule */
struct adb_hit {
	/** the rule */
	struct adb_rule* r;
	/** its list */
	struct adb_list* l;
};

/* ------------------------------------------------------------ helpers */

/** ASCII whitespace as Go's strings.TrimSpace takes it */
static int
ab_space(int c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
		c == '\v' || c == '\f';
}

/** is c a "^" separator: not in [ A-Za-z0-9.%_-] */
static int
ab_sep(int c)
{
	return !(c == ' ' || (c >= 'a' && c <= 'z') ||
		(c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
		c == '.' || c == '%' || c == '_' || c == '-');
}

/** is c in the "||" subdomain prefix class [a-z0-9_.-] (lowercase H) */
static int
ab_prefixclass(int c)
{
	return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
		c == '_' || c == '.' || c == '-';
}

/** lowercase ASCII copy */
static void
ab_lower(char* dst, const char* src, size_t len)
{
	size_t i;
	for(i = 0; i < len; i++)
		dst[i] = (char)tolower((unsigned char)src[i]);
	dst[len] = 0;
}

/** keyed hash of a byte string (SipHash-2-4, a random key per list: a
 * list cannot be made to fill one bucket; and unlike lookup3 it does not
 * depend on a process-wide value that changes after a list is loaded) */
static uint32_t
ab_hash(const char* s, size_t len, const uint8_t* key)
{
	uint8_t out[8];
	(void)siphash((const uint8_t*)s, len, key, out, sizeof(out));
	return (uint32_t)out[0] | ((uint32_t)out[1]<<8) |
		((uint32_t)out[2]<<16) | ((uint32_t)out[3]<<24);
}

/** is the letter a-z A-Z */
static int
ab_alpha(int c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

/**
 * urlfilter's IsDomainName: length <= 253, labels of 1-63 from
 * [A-Za-z0-9-] without a '-' at either end, an "xn--" label at least 8
 * long, a last label of at least 2 that starts and ends with a letter.
 */
static int
ab_is_domain_name(const char* s, size_t len)
{
	size_t i, start = 0;
	if(len == 0 || len > 253)
		return 0;
	for(i = 0; i <= len; i++) {
		if(i == len || s[i] == '.') {
			size_t l = i - start;
			const char* lab = s + start;
			if(l == 0 || l > 63)
				return 0;
			if(lab[0] == '-' || lab[l-1] == '-')
				return 0;
			if(l >= 4 && strncasecmp(lab, "xn--", 4) == 0 && l < 8)
				return 0;
			if(i == len) {
				if(l < 2 || !ab_alpha((unsigned char)lab[0]) ||
					!ab_alpha((unsigned char)lab[l-1]))
					return 0;
			}
			start = i + 1;
			continue;
		}
		if(!(ab_alpha((unsigned char)s[i]) ||
			(s[i] >= '0' && s[i] <= '9') || s[i] == '-'))
			return 0;
	}
	return 1;
}

/**
 * Parse an IP address as Go's netip.ParseAddr: IPv4 dotted decimal
 * without leading zeros, or IPv6 (a %zone is allowed and dropped).
 * @return AF_INET, AF_INET6 or 0.
 */
static int
ab_parse_ip(const char* s, size_t len, uint8_t* out)
{
	char buf[64];
	char* pct;
	if(len == 0 || len >= sizeof(buf))
		return 0;
	memcpy(buf, s, len);
	buf[len] = 0;
	if(strchr(buf, ':')) {
		if((pct = strchr(buf, '%')) != NULL) {
			if(pct[1] == 0)
				return 0;
			*pct = 0;
		}
		if(inet_pton(AF_INET6, buf, out) == 1)
			return AF_INET6;
		return 0;
	} else {
		/* strict: four decimal octets, no leading zeros */
		const char* p = buf;
		int n;
		for(n = 0; n < 4; n++) {
			int v = 0, d = 0;
			if(*p == '0' && p[1] >= '0' && p[1] <= '9')
				return 0;
			while(*p >= '0' && *p <= '9') {
				v = v*10 + (*p - '0');
				if(++d > 3 || v > 255)
					return 0;
				p++;
			}
			if(d == 0)
				return 0;
			out[n] = (uint8_t)v;
			if(n < 3) {
				if(*p != '.')
					return 0;
				p++;
			}
		}
		if(*p != 0)
			return 0;
		return AF_INET;
	}
}

/**
 * A domain name in the presentation format of Go's miekg/dns, without
 * the trailing dot, lowercased: special characters escaped with a
 * backslash, unprintable bytes as \DDD.
 * @return length, or 0 for the root (and on overflow).
 */
static size_t
ab_name_str(const uint8_t* d, size_t dlen, char* out, size_t outlen)
{
	size_t o = 0, i = 0;
	while(i < dlen) {
		uint8_t lab = d[i++], k;
		if(lab == 0)
			break;
		if((lab & 0xc0) || i + lab > dlen)
			return 0; /* no compression in these names */
		if(o > 0) {
			if(o + 1 >= outlen)
				return 0;
			out[o++] = '.';
		}
		for(k = 0; k < lab; k++) {
			uint8_t c = d[i++];
			if(o + 5 >= outlen)
				return 0;
			if(c == '.' || c == ' ' || c == '\'' ||
				c == '@' || c == ';' || c == '(' || c == ')' ||
				c == '"' || c == '\\') {
				/* miekg/dns isDomainNameLabelSpecial, tested
				 * before the range: a space is "\ " */
				out[o++] = '\\';
				out[o++] = (char)c;
			} else if(c < 0x21 || c > 0x7e) {
				snprintf(out + o, outlen - o, "\\%03u",
					(unsigned)c);
				o += 4;
			} else {
				out[o++] = (char)tolower(c);
			}
		}
	}
	out[o] = 0;
	return o;
}

/**
 * An address as Go's net.IP.String prints it: dotted IPv4, also for an
 * IPv4-mapped IPv6 address, else RFC 5952 (as inet_ntop). Some inet_ntop
 * (macOS, glibc) print an address in ::/96 as ::a.b.c.d where Go prints
 * hex groups, so that range is written here; checked against Go on macOS,
 * glibc and musl.
 * @return length, 0 on failure.
 */
static size_t
ab_ip_str(int af, const uint8_t* a, char* out, size_t outlen)
{
	static const uint8_t mapped[12] = {0,0,0,0,0,0,0,0,0,0,0xff,0xff};
	static const uint8_t zero[12] = {0,0,0,0,0,0,0,0,0,0,0,0};
	int r;
	if(af == AF_INET6 && memcmp(a, mapped, 12) == 0) {
		af = AF_INET;
		a += 12;
	} else if(af == AF_INET6 && memcmp(a, zero, 12) == 0 &&
		(a[12] | a[13]) != 0) {
		r = snprintf(out, outlen, "::%x:%x",
			(unsigned)((a[12]<<8) | a[13]),
			(unsigned)((a[14]<<8) | a[15]));
		return (r > 0 && (size_t)r < outlen) ? (size_t)r : 0;
	}
	if(!inet_ntop(af, a, out, (socklen_t)outlen))
		return 0;
	return strlen(out);
}

/* --------------------------------------------------------- list parse */

/** the top-level domains the canaries are under: a list cannot block
 * names under them as a whole (ADB_NCANARY of them) */
static const char* ab_canary_tlds[ADB_NCANARY] = {"com", "net", "org",
	"io", "de", "ru", "co.uk", "xyz", "info", "cn", "app", "dev", "fr",
	"uk", "jp", "br", "in", "it", "nl", "au", "es", "pl", "ca", "eu", "ch",
	"se", "us", "me", "tv", "co", "ae", "sa", "tr", "kr", "mx", "edu",
	"gov", "arpa", "local", "cloud"};

/** deterministic generator for the canaries and probes (xorshift32):
 * the same list gives the same rules, on every load and every machine */
static uint32_t
ab_prng(uint32_t* st)
{
	uint32_t x = *st;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*st = x;
	return x;
}

/** a label of len [a-z0-9], with a '-' inside now and then (len < 64) */
static void
ab_prng_label(uint32_t* st, char* out, int len)
{
	static const char cs[] = "abcdefghijklmnopqrstuvwxyz0123456789";
	int i;
	for(i = 0; i < len; i++) {
		if(i > 0 && i < len-1 && ab_prng(st) % 9 == 0 &&
			out[i-1] != '-')
			out[i] = '-';
		else	out[i] = cs[ab_prng(st) % (sizeof(cs) - 1)];
	}
	out[len] = 0;
}

/** make the canary names of a list, of several shapes. They are fixed
 * (not random per load): they take part in dropping rules of a list not
 * fully trusted, and the same list must give the same rules */
static void
ab_make_canaries(struct adb_list* l)
{
	char lab[64], lab2[64];
	int i;
	uint32_t st = 0x2545f491;
	for(i = 0; i < ADB_NCANARY; i++) {
		const char* tld = ab_canary_tlds[i];
		ab_prng_label(&st, lab, 3 + (int)(ab_prng(&st) % 20));
		ab_prng_label(&st, lab2, 1 + (int)(ab_prng(&st) % 8));
		if(i % 4 == 0)
			snprintf(l->canary[i], ADB_PROBE_W, "%s.%s", lab, tld);
		else if(i % 4 == 1)
			snprintf(l->canary[i], ADB_PROBE_W, "www.%s.%s", lab,
				tld);
		else if(i % 4 == 2)
			snprintf(l->canary[i], ADB_PROBE_W, "%s.%s.%s", lab2,
				lab, tld);
		else	snprintf(l->canary[i], ADB_PROBE_W, "%s-%s.%s", lab,
				lab2, tld);
	}
}

struct adb_list*
adb_list_create(const char* name, int trust)
{
	struct adb_list* l = calloc(1, sizeof(*l));
	if(!l)
		return NULL;
	l->untrusted = (trust != ADB_TRUST_FULL);
	l->domains_only = (trust == ADB_TRUST_DOMAINS);
	l->name = strdup(name ? name : "");
	if(!l->name) {
		free(l);
		return NULL;
	}
	arc4random_buf(l->key, sizeof(l->key));
	ab_make_canaries(l);
	return l;
}

/** free the probes of a list */
static void
ab_probes_free(struct adb_list* l)
{
	free(l->probe);
	l->probe = NULL;
	free(l->probe_ip);
	l->probe_ip = NULL;
	l->nprobe = 0;
	l->probe_cap = 0;
	adb_regex_scratch_delete(l->probe_sc);
	l->probe_sc = NULL;
}

/** is a pattern or regex rule of a downloaded list too broad: it matches
 * names no real blocklist targets (defined further on) */
static int ab_rule_too_broad(struct adb_list* l, struct adb_rule* r);

/** refuse the list while it is read */
static void
ab_refuse(struct adb_list* l, const char* why)
{
	if(!l->refused[0])
		snprintf(l->refused, sizeof(l->refused), "%s", why);
}

/** number of '*' and '^' in a pattern body */
static size_t
ab_wild_count(const char* b, size_t len)
{
	size_t i, n = 0;
	for(i = 0; i < len; i++)
		if(b[i] == '*' || b[i] == '^')
			n++;
	return n;
}

/** the span of a quantifier at p[*i] (0 if none there): the number of
 * repeat counts it allows, at most a name's length; *i moves past it */
static double
ab_rx_span(const char* p, size_t len, size_t* i)
{
	double span = 0;
	size_t j = *i;
	if(j >= len)
		return 0;
	if(p[j] == '*') {
		span = 254;
		j++;
	} else if(p[j] == '+') {
		span = 253;
		j++;
	} else if(p[j] == '?') {
		span = 2;
		j++;
	} else if(p[j] == '{') {
		unsigned long m = 0, n = 0;
		int hasn = 0, comma = 0;
		size_t k = j + 1;
		if(k >= len || p[k] < '0' || p[k] > '9')
			return 0; /* a literal '{' */
		while(k < len && p[k] >= '0' && p[k] <= '9' && m < 100000)
			m = m*10 + (unsigned long)(p[k++] - '0');
		if(k < len && p[k] == ',') {
			comma = 1;
			k++;
			while(k < len && p[k] >= '0' && p[k] <= '9' &&
				n < 100000) {
				n = n*10 + (unsigned long)(p[k++] - '0');
				hasn = 1;
			}
		}
		if(k >= len || p[k] != '}')
			return 0;
		k++;
		if(!comma)
			span = 1;
		else if(!hasn)
			span = (m < 253) ? 254.0 - (double)m : 1;
		else	span = (n >= m) ? (double)(n - m) + 1 : 1;
		j = k;
	} else	return 0;
	if(j < len && p[j] == '?')
		j++; /* lazy */
	*i = j;
	return span;
}

/** set bit c in a 256-bit set */
#define AB_SET(st, c) ((st)[(unsigned char)(c) >> 3] |= \
	(uint8_t)(1u << ((unsigned char)(c) & 7)))
/** is bit c in a 256-bit set */
#define AB_ISSET(st, c) (((st)[(unsigned char)(c) >> 3] >> \
	((unsigned char)(c) & 7)) & 1)

/** add the characters of an escape class letter (d, w, s and their
 * negations) to a set; @return 0 if it is not one of those */
static int
ab_rx_esc_set(char e, uint8_t* set)
{
	uint8_t t[32];
	int c, neg = (e == 'D' || e == 'W' || e == 'S');
	char l = (char)tolower((unsigned char)e);
	if(l != 'd' && l != 'w' && l != 's')
		return 0;
	memset(t, 0, sizeof(t));
	for(c = 0; c < 256; c++) {
		int in = (l == 'd') ? (c >= '0' && c <= '9') :
			(l == 'w') ? (isalnum(c) || c == '_') :
			(c == ' ' || (c >= 9 && c <= 13));
		if(in != neg)
			AB_SET(t, c);
	}
	for(c = 0; c < 32; c++)
		set[c] |= t[c];
	return 1;
}

/** the characters an atom p[a..b) (no quantifier) can match, as a set;
 * every character when it cannot tell (a group, \p{..}) */
static void
ab_rx_atom_set(const char* p, size_t a, size_t b, uint8_t* set)
{
	memset(set, 0, 32);
	if(a >= b)
		return;
	if(p[a] == '[') {
		uint8_t t[32];
		size_t i = a + 1;
		int neg = 0, c, prev = -1;
		memset(t, 0, sizeof(t));
		if(i < b && p[i] == '^') {
			neg = 1;
			i++;
		}
		if(i < b && p[i] == ']') {
			AB_SET(t, ']');
			prev = ']';
			i++;
		}
		while(i < b && p[i] != ']') {
			int ch;
			if(p[i] == '[' && i + 1 < b && p[i+1] == ':') {
				memset(set, 0xff, 32); /* posix: unknown */
				return;
			}
			if(p[i] == '\\' && i + 1 < b) {
				if(ab_rx_esc_set(p[i+1], t)) {
					i += 2;
					prev = -1;
					continue;
				}
				if(isalpha((unsigned char)p[i+1])) {
					memset(set, 0xff, 32);
					return;
				}
				ch = (unsigned char)p[i+1];
				i += 2;
			} else if(p[i] == '-' && prev >= 0 && i + 1 < b &&
				p[i+1] != ']') {
				int hi = (unsigned char)p[i+1];
				if(p[i+1] == '\\' && i + 2 < b) {
					hi = (unsigned char)p[i+2];
					i++;
				}
				for(c = prev; c <= hi; c++)
					AB_SET(t, c);
				i += 2;
				prev = -1;
				continue;
			} else	ch = (unsigned char)p[i++];
			AB_SET(t, ch);
			prev = ch;
		}
		for(c = 0; c < 32; c++)
			set[c] = neg ? (uint8_t)~t[c] : t[c];
		/* names are matched lowercase, the regex caselessly */
		for(c = 'a'; c <= 'z'; c++)
			if(AB_ISSET(set, c) || AB_ISSET(set, c - 32)) {
				AB_SET(set, c);
				AB_SET(set, c - 32);
			}
		return;
	}
	if(p[a] == '\\' && a + 1 < b) {
		if(ab_rx_esc_set(p[a+1], set))
			return;
		if(isalpha((unsigned char)p[a+1]))
			memset(set, 0xff, 32);
		else	AB_SET(set, p[a+1]);
		return;
	}
	if(p[a] == '.' || p[a] == '(') {
		memset(set, 0xff, 32);
		return;
	}
	AB_SET(set, tolower((unsigned char)p[a]));
	AB_SET(set, toupper((unsigned char)p[a]));
}

/** the literal character an atom p[a..b) is, or -1 if it is not one */
static int
ab_rx_atom_lit(const char* p, size_t a, size_t b)
{
	if(b == a + 1 && !strchr(".^$|()[]{}*+?\\", p[a]))
		return tolower((unsigned char)p[a]);
	if(b == a + 2 && p[a] == '\\' && !isalnum((unsigned char)p[a+1]))
		return (unsigned char)p[a+1];
	return -1;
}

/** the cost of a regex sequence up to ')' or the end: the product of its
 * atoms' repeat spans, summed over alternatives. A repeat followed by a
 * literal its characters cannot match does not backtrack (PCRE2 makes it
 * possessive), it adds no factor. *var is set if it has a repeat of more
 * than one count or alternatives, *bad if a group with one of those is
 * repeated (other than optionally): that backtracks without bound, as
 * (a+)+ and (a|aa)+ do. At the top level, a required literal that no name
 * or address text has ([a-z0-9._:-]) ends the cost: the match does not
 * get past it */
static double
ab_rx_seq(const char* p, size_t len, size_t* i, int* var, int* bad,
	int depth)
{
	double sum = 0, prod = 1, pend_span = 1;
	uint8_t pend_set[32];
	int anyvar = 0, pend = 0;
	while(*i < len) {
		char c = p[*i];
		double atom = 1, span;
		int atomvar = 0, lit;
		size_t a0 = *i, a1;
		if(c == ')')
			break;
		if(c == '|') {
			sum += prod;
			prod = 1;
			anyvar = 1;
			pend = 0;
			(*i)++;
			continue;
		}
		if(c == '(') {
			(*i)++;
			if(*i < len && p[*i] == '?') {
				/* (?flags) (?flags:...) (?P<n>...) (?<n>...) */
				while(*i < len && p[*i] != ':' && p[*i] != ')' &&
					p[*i] != '>')
					(*i)++;
				if(*i < len && p[*i] == ')') {
					(*i)++;
					continue;
				}
				if(*i < len)
					(*i)++;
			}
			if(depth > 32) {
				*bad = 1;
				return 1e12;
			}
			atom = ab_rx_seq(p, len, i, &atomvar, bad, depth+1);
			if(*i < len && p[*i] == ')')
				(*i)++;
		} else if(c == '[') {
			(*i)++;
			if(*i < len && p[*i] == '^')
				(*i)++;
			if(*i < len && p[*i] == ']')
				(*i)++;
			while(*i < len && p[*i] != ']') {
				if(p[*i] == '\\')
					(*i)++;
				(*i)++;
			}
			if(*i < len)
				(*i)++;
		} else if(c == '\\') {
			(*i) += 2;
			if(*i <= len && isalpha((unsigned char)p[*i-1]) &&
				strchr("xpP", p[*i-1]) && *i < len &&
				p[*i] == '{') {
				while(*i < len && p[*i] != '}')
					(*i)++;
				if(*i < len)
					(*i)++;
			}
		} else	(*i)++;
		if(*i > len)
			*i = len;
		a1 = *i;
		lit = ab_rx_atom_lit(p, a0, a1);
		/* the repeat before an atom it shares no character with is
		 * possessive (PCRE2 auto-possessifies it) */
		if(pend && c != '(') {
			uint8_t cur[32];
			int k, overlap = 0;
			ab_rx_atom_set(p, a0, a1, cur);
			for(k = 0; k < 32; k++)
				if(cur[k] & pend_set[k])
					overlap = 1;
			if(!overlap)
				prod /= pend_span;
		}
		pend = 0;
		span = ab_rx_span(p, len, i);
		/* a required literal no name has: the rest is not reached */
		if(depth == 0 && lit >= 0 && span <= 1 && !(isalnum(lit) ||
			lit == '.' || lit == '_' || lit == ':' || lit == '-')) {
			int dep = 0;
			while(*i < len) {
				char ch = p[*i];
				if(ch == '\\') {
					(*i) += 2;
					continue;
				}
				if(ch == '[') {
					(*i)++;
					if(*i < len && p[*i] == '^')
						(*i)++;
					if(*i < len && p[*i] == ']')
						(*i)++;
					while(*i < len && p[*i] != ']') {
						if(p[*i] == '\\')
							(*i)++;
						(*i)++;
					}
					if(*i < len)
						(*i)++;
					continue;
				}
				if(ch == '(')
					dep++;
				else if(ch == ')' && dep > 0)
					dep--;
				else if(ch == '|' && dep == 0)
					break;
				(*i)++;
			}
			if(*i > len)
				*i = len;
			if(*i < len) {
				/* an alternative after it is still reached */
				sum += 0;
				prod = 1;
				anyvar = 1;
				(*i)++;
				continue;
			}
			*var = anyvar;
			return sum;
		}
		if(span > 1) {
			if(atomvar && span > 2)
				*bad = 1;
			atomvar = 1;
			atom *= span;
			if(c != '(') {
				pend = 1;
				pend_span = span;
				ab_rx_atom_set(p, a0, a1, pend_set);
			}
		}
		if(atomvar)
			anyvar = 1;
		prod *= atom;
		if(prod > 1e12)
			prod = 1e12;
	}
	*var = anyvar;
	return sum + prod;
}

/** static cost estimate of a regex on a name of 253 characters, steps:
 * its sequence cost, times the start positions (one when it starts with
 * '^', all of them otherwise).
 * A regex that repeats a group with a repeat inside costs without bound
 * (backtracking), it gets the largest cost. Independent of the PCRE2
 * build, so the same list gives the same rules everywhere */
static double
ab_rx_cost(const char* p, size_t len)
{
	size_t i = 0;
	int var = 0, bad = 0;
	double starts, seq;
	/* every start position, unless anchored: a client picks the name,
	 * so a leading literal can be at every position of it */
	if(len > 0 && p[0] == '^')
		starts = 1;
	else	starts = 253;
	seq = ab_rx_seq(p, len, &i, &var, &bad, 0);
	if(bad || i < len)
		return 1e12;
	return starts * seq;
}

/** add a scanned rule */
static int
ab_add_scan(struct adb_list* l, struct adb_rule* r)
{
	if(l->nscan >= l->cscan) {
		size_t c = l->cscan ? l->cscan*2 : 64;
		struct adb_rule** s = realloc(l->scan, c*sizeof(*s));
		if(!s)
			return 0;
		l->scan = s;
		l->cscan = c;
	}
	l->scan[l->nscan++] = r;
	return 1;
}

/** free restrictions */
static void
ab_opts_free(struct adb_opts* o)
{
	size_t i;
	if(!o)
		return;
	free(o->dt_perm);
	free(o->dt_rest);
	for(i = 0; i < o->ndeny; i++)
		free(o->deny[i]);
	free(o->deny);
	free(o->cl_perm);
	free(o->cl_rest);
	free(o->canon);
	free(o);
}

/** free a rule */
static void
ab_rule_free(struct adb_rule* r)
{
	if(!r)
		return;
	ab_opts_free(r->opts);
	adb_regex_free(r->re);
	free(r);
}

/** is the line cosmetic: the first '#' (or else the first '$') starts a
 * cosmetic marker, not after a space */
static int
ab_cosmetic(const char* s)
{
	static const char* hash[] = {"##", "#@#", "#?#", "#@?#", "#$#",
		"#@$#", "#$?#", "#@$?#", "#%#", "#@%#", NULL};
	static const char* dollar[] = {"$$", "$@$", NULL};
	const char* p;
	int i;
	if((p = strchr(s, '#')) != NULL && (p == s || p[-1] != ' ')) {
		for(i = 0; hash[i]; i++)
			if(strncmp(p, hash[i], strlen(hash[i])) == 0)
				return 1;
	}
	if((p = strchr(s, '$')) != NULL && (p == s || p[-1] != ' ')) {
		for(i = 0; dollar[i]; i++)
			if(strncmp(p, dollar[i], strlen(dollar[i])) == 0)
				return 1;
	}
	return 0;
}

/** public suffixes of more than one label (a subset of the Public Suffix
 * List: the common country second levels and large hosting suffixes): a
 * downloaded list may not block or except one of them as a whole */
static const char* ab_suffixes[] = {
	"ac.ae", "ac.at", "ac.cn", "ac.id", "ac.il", "ac.in", "ac.jp",
	"ac.kr", "ac.nz", "ac.th", "ac.uk", "ac.za", "akamaized.net",
	"amazonaws.com", "appspot.com", "art.br", "asn.au", "azureedge.net",
	"azurewebsites.net", "blogspot.com", "br.com", "cloudapp.net",
	"cloudfront.net", "cn.com", "co.ae", "co.at", "co.id", "co.il",
	"co.in", "co.jp", "co.ke", "co.kr", "co.nz", "co.th", "co.uk",
	"co.za", "com.ar", "com.au", "com.bd", "com.br", "com.by", "com.cn",
	"com.co", "com.ec", "com.eg", "com.es", "com.gr", "com.hk", "com.kw",
	"com.kz", "com.lk", "com.mx", "com.my", "com.ng", "com.np", "com.pe",
	"com.ph", "com.pk", "com.pl", "com.pt", "com.qa", "com.ru", "com.sa",
	"com.sg", "com.tr", "com.tw", "com.ua", "com.ve", "com.vn", "de.com",
	"ed.jp", "edu.au", "edu.br", "edu.cn", "edu.eg", "edu.es", "edu.gr",
	"edu.hk", "edu.mx", "edu.my", "edu.ng", "edu.ph", "edu.pk", "edu.sa",
	"edu.sg", "edu.tr", "edu.tw", "edu.vn", "eu.com", "eu.org",
	"fastly.net", "firebaseapp.com", "firm.in", "gen.in", "gen.tr",
	"github.io", "gitlab.io", "go.id", "go.jp", "go.kr", "go.th",
	"gob.ar", "gob.es", "gob.mx", "gob.pe", "googleusercontent.com",
	"gov.ae", "gov.au", "gov.br", "gov.cn", "gov.co", "gov.eg", "gov.gr",
	"gov.hk", "gov.il", "gov.in", "gov.my", "gov.ng", "gov.ph", "gov.pk",
	"gov.pt", "gov.sa", "gov.sg", "gov.tr", "gov.tw", "gov.ua", "gov.uk",
	"gov.vn", "gov.za", "govt.nz", "gr.jp", "gv.at", "herokuapp.com",
	"id.au", "idv.tw", "in.th", "in.ua", "ind.in", "jpn.com", "ltd.uk",
	"me.uk", "msk.ru", "my.id", "ne.jp", "ne.kr", "net.ae", "net.ar",
	"net.au", "net.br", "net.cn", "net.co", "net.hk", "net.il", "net.in",
	"net.mx", "net.my", "net.nz", "net.pe", "net.ph", "net.pl", "net.ru",
	"net.sa", "net.sg", "net.tr", "net.tw", "net.ua", "net.uk", "net.vn",
	"net.za", "netlify.app", "nhs.uk", "nom.es", "or.at", "or.id",
	"or.jp", "or.ke", "or.kr", "or.th", "org.ar", "org.au", "org.br",
	"org.cn", "org.co", "org.es", "org.hk", "org.il", "org.in", "org.kz",
	"org.mx", "org.my", "org.ng", "org.nz", "org.pe", "org.ph", "org.pk",
	"org.pl", "org.pt", "org.ru", "org.sa", "org.sg", "org.tr", "org.tw",
	"org.ua", "org.uk", "org.vn", "org.za", "pages.dev", "plc.uk",
	"re.kr", "ru.com", "sa.com", "sch.uk", "spb.ru", "uk.com", "us.com",
	"vercel.app", "web.app", "web.id", "web.za", "workers.dev", "za.com"
};

/** compare for bsearch of ab_suffixes */
static int
ab_suffix_cmp(const void* key, const void* elem)
{
	return strcmp((const char*)key, *(const char* const*)elem);
}

/**
 * Is a name too wide for a downloaded list to block or except as a whole:
 * a single label (a top-level domain), a public suffix of more labels, or
 * a name with a numeric last label that is not an IPv4 address (||3.4^
 * would match every answer address ending in .3.4).
 * @param name: the name (any case), len long.
 */
static int
ab_wide_name(const char* name, size_t len)
{
	char low[ADBLOCK_MAX_LINE+1];
	const char* last;
	size_t i, labels = 1, lastlen;
	int lastnum = 1, allnum = 1;
	if(len == 0 || len > ADBLOCK_MAX_LINE)
		return 1;
	ab_lower(low, name, len);
	if(len > 0 && low[len-1] == '.')
		low[--len] = 0;
	if(len == 0)
		return 1;
	for(i = 0; i < len; i++)
		if(low[i] == '.')
			labels++;
	if(labels == 1)
		return 1;
	if(bsearch(low, ab_suffixes, sizeof(ab_suffixes)/sizeof(ab_suffixes[0]),
		sizeof(ab_suffixes[0]), ab_suffix_cmp))
		return 1;
	last = strrchr(low, '.') + 1;
	lastlen = strlen(last);
	for(i = 0; i < lastlen; i++)
		if(last[i] < '0' || last[i] > '9')
			lastnum = 0;
	for(i = 0; i < len; i++)
		if(low[i] != '.' && (low[i] < '0' || low[i] > '9'))
			allnum = 0;
	if(lastnum && !(allnum && labels == 4))
		return 1;
	return 0;
}

/** add a hosts entry */
static int
ab_add_host(struct adb_list* l, int af, const uint8_t* ip, const char* name,
	size_t len)
{
	static const uint8_t lo4[4] = {127,0,0,1};
	static const uint8_t lo6[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
	static const uint8_t zero[16] = {0};
	struct adb_host* h;
	if(l->untrusted) {
		/* a downloaded list blocks, it does not point names at
		 * addresses of its choosing */
		if(ab_wide_name(name, len)) {
			l->st.skip_tld++;
			return 1;
		}
		if(!(af == AF_INET && (memcmp(ip, zero, 4) == 0 ||
			memcmp(ip, lo4, 4) == 0)) && !(af == AF_INET6 &&
			(memcmp(ip, zero, 16) == 0 || memcmp(ip, lo6, 16) == 0))) {
			l->st.hosts_rewritten++;
			ip = zero;
		}
	}
	h = malloc(sizeof(*h) + len + 1);
	if(!h) {
		l->nomem = 1;
		return 0;
	}
	h->af = af;
	memcpy(h->ip, ip, af == AF_INET ? 4 : 16);
	h->name = (char*)(h + 1);
	memcpy(h->name, name, len);
	h->name[len] = 0;
	h->len = len;
	h->next = l->hparse;
	l->hparse = h;
	l->nhost++;
	l->st.hosts++;
	return 1;
}

/** try the line as a hosts rule; @return 1 if it is one */
static int
ab_hosts_line(struct adb_list* l, const char* s, size_t len)
{
	char buf[ADBLOCK_MAX_LINE+1];
	const char* tok[2];
	size_t toklen[2], ntok = 0, i;
	const char* p, *hash;
	uint8_t ip[16];
	int af;
	memcpy(buf, s, len);
	buf[len] = 0;
	/* urlfilter cuts at a '#' after the start, and drops the character
	 * before it too */
	if((hash = strchr(buf, '#')) != NULL && hash > buf)
		buf[hash - buf - 1] = 0;
	/* the first two fields */
	for(p = buf; *p && ntok < 2; ) {
		while(*p && ab_space((unsigned char)*p))
			p++;
		if(!*p)
			break;
		tok[ntok] = p;
		while(*p && !ab_space((unsigned char)*p))
			p++;
		toklen[ntok] = (size_t)(p - tok[ntok]);
		ntok++;
	}
	if(ntok == 0)
		return 0;
	if(ntok == 1) {
		if(!ab_is_domain_name(tok[0], toklen[0]))
			return 0;
		memset(ip, 0, sizeof(ip));
		(void)ab_add_host(l, AF_INET, ip, tok[0], toklen[0]);
		return 1;
	}
	if((af = ab_parse_ip(tok[0], toklen[0], ip)) == 0)
		return 0;
	/* every following field is a name, taken as written */
	for(p = tok[1]; *p; ) {
		const char* n;
		while(*p && ab_space((unsigned char)*p))
			p++;
		if(!*p)
			break;
		n = p;
		while(*p && !ab_space((unsigned char)*p))
			p++;
		i = (size_t)(p - n);
		if(!ab_add_host(l, af, ip, n, i))
			return 1;
	}
	return 1;
}

/** content types of network rules */
static const char* ab_ctypes[] = {"script", "stylesheet", "subdocument",
	"object", "image", "xmlhttprequest", "media", "font", "websocket",
	"ping", "other", NULL};
/** options that keep a rule out of DNS (urlfilter knows them; a rule
 * with one parses, or fails, but is not loaded in the DNS engine) */
static const char* ab_nondns[] = {"match-case", "third-party",
	"first-party", "popup", "empty", "mp4", "domain", "elemhide",
	"generichide", "genericblock", "jsinject", "urlblock", "content",
	"extension", "stealth", "document", "respgeo", NULL};

/** split a value on '|' into a NULL-terminated array of strings in
 * buf (modified); @return count, -1 if too many */
static int
ab_split_bar(char* v, char** out, int max)
{
	int n = 0;
	char* p = v;
	if(!*v)
		return 0;
	for(;;) {
		char* bar = strchr(p, '|');
		if(n >= max)
			return -1;
		out[n++] = p;
		if(!bar)
			break;
		*bar = 0;
		p = bar + 1;
	}
	return n;
}

/** compare strings for qsort */
static int
ab_strcmp_q(const void* a, const void* b)
{
	return strcmp(*(char* const*)a, *(char* const*)b);
}

/** parse a CIDR or address for $client; @return 0 if it is not one */
static int
ab_parse_cidr(const char* s, struct adb_cidr* c)
{
	char buf[64];
	const char* slash = strchr(s, '/');
	size_t len = slash ? (size_t)(slash - s) : strlen(s);
	if(len >= sizeof(buf))
		return 0;
	memcpy(buf, s, len);
	buf[len] = 0;
	memset(c, 0, sizeof(*c));
	if((c->af = ab_parse_ip(buf, len, c->a)) == 0)
		return 0;
	c->bits = c->af == AF_INET ? 32 : 128;
	if(slash) {
		char* end;
		long b = strtol(slash + 1, &end, 10);
		if(*end || end == slash + 1 || b < 0 || b > c->bits)
			return 0;
		c->bits = (int)b;
	}
	return 1;
}

/** does the address fall in the range */
static int
ab_cidr_match(const struct adb_cidr* c, int af, const uint8_t* a)
{
	int full = c->bits / 8, rest = c->bits % 8;
	if(c->af != af)
		return 0;
	if(memcmp(c->a, a, (size_t)full) != 0)
		return 0;
	if(rest) {
		uint8_t mask = (uint8_t)(0xff << (8 - rest));
		if((c->a[full] & mask) != (a[full] & mask))
			return 0;
	}
	return 1;
}

/** outcome of parsing options */
enum ab_optres {
	ab_opt_ok = 0,
	ab_opt_invalid,		/* the rule fails to parse */
	ab_opt_nondns,		/* the rule is not loaded in DNS */
	ab_opt_unsupported,	/* supported by AdGuard, not here */
	ab_opt_untrusted,	/* a restriction a downloaded list may not use */
	ab_opt_nomem		/* out of memory */
};

/** append to the canonical text */
static void
ab_canon_add(char* canon, size_t len, const char* what)
{
	size_t l = strlen(canon);
	snprintf(canon + l, len - l, "%s%s", l ? ";" : "", what);
}

/** split a value on '|', dropping empty parts (urlfilter's
 * splitWithEscapeCharacter, as $client uses it); @return count, -1 if
 * too many */
static int
ab_split_bar_noempty(char* v, char** out, int max)
{
	int n = 0;
	char* p = v;
	for(;;) {
		char* bar = strchr(p, '|');
		if(bar)
			*bar = 0;
		if(*p) {
			if(n >= max)
				return -1;
			out[n++] = p;
		}
		if(!bar)
			break;
		p = bar + 1;
	}
	return n;
}

/** the state of one restriction option; the last one of a kind wins */
struct ab_optstate {
	/** $dnstype: permitted, restricted */
	uint16_t dt_perm[64], dt_rest[64];
	/** counts */
	size_t n_dt_perm, n_dt_rest;
	/** $denyallow values (point into the option text) */
	char* deny[64];
	/** count */
	size_t ndeny;
	/** $client: addresses permitted, restricted */
	struct adb_cidr cl_perm[32], cl_rest[32];
	/** counts */
	size_t n_cl_perm, n_cl_rest;
	/** $client names permitted (they never match a client here) */
	size_t n_name_perm;
	/** $client canonical entries, for $badfilter */
	char client_txt[32][80];
	/** count */
	int nclient;
	/** $ctag: a permitted tag is present (never matches here) */
	int ctag_perm;
	/** $ctag restricted tags */
	char* ctag_rest[32];
	/** count */
	int nctag;
	/** which kinds are present */
	int has_dt, has_deny, has_client, has_ctag;
};

/** the canonical text of a $client entry: a masked prefix, or a name */
static void
ab_client_canon(int neg, const char* name, const struct adb_cidr* c,
	char* out, size_t outlen)
{
	if(c) {
		char ip[64];
		struct adb_cidr m = *c;
		int full = m.bits / 8, rest = m.bits % 8, k;
		int bytes = m.af == AF_INET ? 4 : 16;
		if(rest) {
			m.a[full] &= (uint8_t)(0xff << (8 - rest));
			full++;
		}
		for(k = full; k < bytes; k++)
			m.a[k] = 0;
		if(!inet_ntop(m.af, m.a, ip, sizeof(ip)))
			ip[0] = 0;
		snprintf(out, outlen, "%s%s/%d", neg?"~":"", ip, m.bits);
	} else {
		snprintf(out, outlen, "%sname:%s", neg?"~":"", name);
	}
}

/** parse a $client value into st (the last $client wins) */
static enum ab_optres
ab_opt_client(char* val, struct ab_optstate* st)
{
	char* v[32];
	int n, j;
	st->n_cl_perm = st->n_cl_rest = st->n_name_perm = 0;
	st->nclient = 0;
	st->has_client = 0;
	/* urlfilter parseClients: an empty value is an error, a value of
	 * only separators ("|") gives no clients: no restriction */
	if(!val || !*val)
		return ab_opt_invalid;
	n = ab_split_bar_noempty(val, v, 32);
	if(n < 0)
		return ab_opt_invalid;
	if(n == 0)
		return ab_opt_ok;
	for(j = 0; j < n; j++) {
		int cneg = (v[j][0] == '~');
		char* c = v[j] + cneg;
		struct adb_cidr cidr;
		size_t cl = strlen(c);
		if(cl >= 2 && (c[0] == '"' || c[0] == '\'') &&
			c[cl-1] == c[0]) {
			c[cl-1] = 0;
			c++;
			cl -= 2;
		}
		if(cl == 0)
			return ab_opt_invalid; /* urlfilter: empty client */
		if(ab_parse_cidr(c, &cidr)) {
			if(cneg)
				st->cl_rest[st->n_cl_rest++] = cidr;
			else	st->cl_perm[st->n_cl_perm++] = cidr;
			ab_client_canon(cneg, NULL, &cidr,
				st->client_txt[st->nclient++], 80);
		} else {
			if(!cneg)
				st->n_name_perm++;
			ab_client_canon(cneg, c, NULL,
				st->client_txt[st->nclient++], 80);
		}
	}
	st->has_client = 1;
	return ab_opt_ok;
}

/**
 * Parse the options of a network rule as urlfilter does: options split
 * on ',' (empty ones dropped), names case-sensitive, a value on a flag
 * option ignored, the last $dnstype, $denyallow, $client and $ctag win.
 * @param opts: the option text (modified).
 * @param untrusted: the list is downloaded; refuse the restrictions.
 * @param flags: gets R_IMPORTANT, R_BADFILTER.
 * @param out: the restrictions, allocated when there are any.
 * @return result.
 */
static enum ab_optres
ab_parse_opts(char* opts, int untrusted, uint32_t* flags,
	struct adb_opts** out)
{
	char* parts[64];
	int nparts = 0, i, j;
	char* p = opts, *w;
	struct adb_opts* o;
	char canon[2048];
	char* types[16];
	int ntypes = 0, perm_type = 0;
	struct ab_optstate* st;
	enum ab_optres res = ab_opt_ok;
	*out = NULL;
	canon[0] = 0;
	/* split on ',' not after a '\'; unescape "\," and "\$"; drop empty
	 * options ("a,,b", "a,", ",a") */
	parts[nparts++] = opts;
	for(w = p; *p; p++) {
		if(*p == '\\' && (p[1] == ',' || p[1] == '$')) {
			*w++ = *++p;
			continue;
		}
		if(*p == ',') {
			if(w == parts[nparts-1])
				continue;
			*w++ = 0;
			if(nparts >= 64)
				return ab_opt_invalid;
			parts[nparts++] = w;
			continue;
		}
		*w++ = *p;
	}
	*w = 0;
	if(*parts[nparts-1] == 0)
		nparts--;
	if(!(st = calloc(1, sizeof(*st))))
		return ab_opt_nomem;
	for(i = 0; i < nparts && res == ab_opt_ok; i++) {
		char* name = parts[i], *val = strchr(name, '=');
		int neg = 0;
		if(val)
			*val++ = 0;
		if(name[0] == '~') {
			neg = 1;
			name++;
		}
		if(strcmp(name, "important") == 0 && !neg) {
			*flags |= R_IMPORTANT; /* a value is ignored */
		} else if(strcmp(name, "badfilter") == 0 && !neg) {
			*flags |= R_BADFILTER;
		} else if(strcmp(name, "dnsrewrite") == 0) {
			res = ab_opt_unsupported;
		} else if(strcmp(name, "dnstype") == 0 && !neg) {
			char* v[64];
			int n = val ? ab_split_bar(val, v, 64) : 0;
			st->n_dt_perm = st->n_dt_rest = 0;
			if(n <= 0)
				res = ab_opt_invalid;
			for(j = 0; j < n && res == ab_opt_ok; j++) {
				int tneg = (v[j][0] == '~');
				const char* tn = v[j] + tneg;
				sldns_rr_type t;
				if(!*tn || strncasecmp(tn, "TYPE", 4) == 0 ||
					strcasecmp(tn, "NONE") == 0 ||
					strcasecmp(tn, "RESERVED") == 0 ||
					(t = sldns_get_rr_type_by_name(tn)) == 0) {
					res = ab_opt_invalid;
					break;
				}
				if(tneg)
					st->dt_rest[st->n_dt_rest++] = (uint16_t)t;
				else	st->dt_perm[st->n_dt_perm++] = (uint16_t)t;
			}
			st->has_dt = 1;
		} else if(strcmp(name, "denyallow") == 0 && !neg) {
			int n = val ? ab_split_bar(val, st->deny, 64) : 0;
			st->ndeny = 0;
			if(n <= 0)
				res = ab_opt_invalid;
			for(j = 0; j < n && res == ab_opt_ok; j++) {
				size_t vl = strlen(st->deny[j]);
				if(st->deny[j][0] == '~')
					res = ab_opt_invalid;
				else if(vl >= 2 && strcmp(st->deny[j]+vl-2, ".*")
					== 0)
					res = ab_opt_unsupported;
				else if(!ab_is_domain_name(st->deny[j], vl))
					res = ab_opt_invalid;
			}
			if(res == ab_opt_ok)
				st->ndeny = (size_t)n;
			st->has_deny = 1;
		} else if(strcmp(name, "client") == 0 && !neg) {
			res = ab_opt_client(val, st);
		} else if(strcmp(name, "ctag") == 0 && !neg) {
			char* v[32];
			int n = val ? ab_split_bar(val, v, 32) : 0;
			st->ctag_perm = 0;
			st->nctag = 0;
			if(n <= 0)
				res = ab_opt_invalid;
			for(j = 0; j < n && res == ab_opt_ok; j++) {
				int tneg = (v[j][0] == '~');
				char* t = v[j] + tneg;
				/* urlfilter isValidCTag: an empty tag is valid
				 * (it never matches, a client has no tags) */
				for(w = t; *w && res == ab_opt_ok; w++)
					if(!((*w >= 'a' && *w <= 'z') ||
						(*w >= '0' && *w <= '9') ||
						*w == '_'))
						res = ab_opt_invalid;
				if(!tneg)
					st->ctag_perm = 1;
				else	st->ctag_rest[st->nctag++] = t;
			}
			st->has_ctag = 1;
		} else {
			int k, known = 0;
			for(k = 0; ab_ctypes[k]; k++) {
				if(strcmp(name, ab_ctypes[k]) == 0) {
					/* a value is ignored */
					known = 1;
					if(neg) {
						if(ntypes < 16)
							types[ntypes++] =
								name - 1;
					} else perm_type = 1;
				}
			}
			for(k = 0; !known && ab_nondns[k]; k++) {
				if(strcmp(name, ab_nondns[k]) == 0) {
					known = 1;
					res = ab_opt_nondns;
				}
			}
			if(!known)
				res = ab_opt_invalid;
		}
	}
	if(res != ab_opt_ok) {
		free(st);
		return res;
	}
	/* a permitted content type never matches a DNS request (it is a
	 * document request); a permitted $ctag never matches without
	 * client tags */
	if(perm_type || (st->has_ctag && st->ctag_perm)) {
		free(st);
		return ab_opt_nondns;
	}
	/* a downloaded list may only block and allow names, for everyone:
	 * restricted rules are how a hacked list would block everything
	 * for some clients or types while passing the checks */
	if(untrusted && (st->has_dt || st->has_deny || st->has_client ||
		st->has_ctag)) {
		free(st);
		return ab_opt_untrusted;
	}
	/* canonical text of what $badfilter compares */
	if(ntypes) {
		qsort(types, (size_t)ntypes, sizeof(char*), ab_strcmp_q);
		for(j = 0; j < ntypes; j++)
			if(j == 0 || strcmp(types[j], types[j-1]) != 0)
				ab_canon_add(canon, sizeof(canon), types[j]);
	}
	if(st->nclient) {
		char* ct[32];
		for(j = 0; j < st->nclient; j++)
			ct[j] = st->client_txt[j];
		qsort(ct, (size_t)st->nclient, sizeof(char*), ab_strcmp_q);
		ab_canon_add(canon, sizeof(canon), "client:");
		for(j = 0; j < st->nclient; j++)
			if(j == 0 || strcmp(ct[j], ct[j-1]) != 0)
				ab_canon_add(canon, sizeof(canon), ct[j]);
	}
	if(st->nctag) {
		qsort(st->ctag_rest, (size_t)st->nctag, sizeof(char*),
			ab_strcmp_q);
		ab_canon_add(canon, sizeof(canon), "ctag:");
		for(j = 0; j < st->nctag; j++)
			if(j == 0 || strcmp(st->ctag_rest[j],
				st->ctag_rest[j-1]) != 0)
				ab_canon_add(canon, sizeof(canon),
					st->ctag_rest[j]);
	}
	if(!(st->has_dt || st->has_deny || st->has_client || st->has_ctag)
		&& !canon[0]) {
		free(st);
		return ab_opt_ok;
	}
	if(!(o = calloc(1, sizeof(*o))))
		goto nomem;
	o->restricted = st->has_dt || st->has_deny || st->has_client ||
		st->has_ctag;
	if(canon[0] && !(o->canon = strdup(canon)))
		goto nomem;
	if(st->n_dt_perm) {
		if(!(o->dt_perm = malloc(st->n_dt_perm * sizeof(uint16_t))))
			goto nomem;
		memcpy(o->dt_perm, st->dt_perm, st->n_dt_perm*sizeof(uint16_t));
		o->n_dt_perm = st->n_dt_perm;
	}
	if(st->n_dt_rest) {
		if(!(o->dt_rest = malloc(st->n_dt_rest * sizeof(uint16_t))))
			goto nomem;
		memcpy(o->dt_rest, st->dt_rest, st->n_dt_rest*sizeof(uint16_t));
		o->n_dt_rest = st->n_dt_rest;
	}
	if(st->ndeny) {
		if(!(o->deny = calloc(st->ndeny, sizeof(char*))))
			goto nomem;
		for(j = 0; j < (int)st->ndeny; j++) {
			if(!(o->deny[j] = strdup(st->deny[j])))
				goto nomem;
			o->ndeny = (size_t)j + 1;
		}
	}
	if(st->n_cl_perm) {
		if(!(o->cl_perm = malloc(st->n_cl_perm * sizeof(*o->cl_perm))))
			goto nomem;
		memcpy(o->cl_perm, st->cl_perm, st->n_cl_perm *
			sizeof(*o->cl_perm));
		o->n_cl_perm = st->n_cl_perm;
	}
	if(st->n_cl_rest) {
		if(!(o->cl_rest = malloc(st->n_cl_rest * sizeof(*o->cl_rest))))
			goto nomem;
		memcpy(o->cl_rest, st->cl_rest, st->n_cl_rest *
			sizeof(*o->cl_rest));
		o->n_cl_rest = st->n_cl_rest;
	}
	o->n_name_perm = st->n_name_perm;
	free(st);
	*out = o;
	return ab_opt_ok;
nomem:
	ab_opts_free(o);
	free(st);
	return ab_opt_nomem;
}

/**
 * urlfilter's findRegexpShortcut, the literal that must be in
 * "http://" + H before the regex is tried.
 * @param re: the regex text (without the slashes), len long.
 * @param out: the shortcut, lowercase; ADBLOCK_MAX_LINE+8 big.
 */
static void
ab_regex_shortcut(const char* re, size_t len, char* out)
{
	char buf[ADBLOCK_MAX_LINE+8];
	size_t n, i, best = 0, bestlen = 0, start;
	const char open[3] = {'{', '(', '['};
	const char close[3] = {'}', ')', ']'};
	int k;
	out[0] = 0;
	if(memchr(re, '?', len))
		return;
	/* prepend "..." */
	memcpy(buf, "...", 3);
	memcpy(buf + 3, re, len);
	n = len + 3;
	buf[n] = 0;
	/* ([^\\])\X.*[^\\]\Y -> $1... (greedy: the first X not after a
	 * backslash, to the last Y not after a backslash) */
	for(k = 0; k < 3; k++) {
		size_t a = 0, b = 0;
		int found_a = 0, found_b = 0;
		for(i = 1; i < n; i++)
			if(buf[i] == open[k] && buf[i-1] != '\\') {
				a = i;
				found_a = 1;
				break;
			}
		if(!found_a)
			continue;
		/* the regex needs at least one char between, [^\\] before
		 * the closing one, so the closing one is at a+2 or later */
		for(i = n; i-- > a + 2; )
			if(buf[i] == close[k] && buf[i-1] != '\\') {
				b = i;
				found_b = 1;
				break;
			}
		if(!found_b)
			continue;
		/* keep buf[0..a-1], put "...", then buf[b+1..] */
		memmove(buf + a + 3, buf + b + 1, n - b);
		memcpy(buf + a, "...", 3);
		n = a + 3 + (n - b - 1);
		buf[n] = 0;
	}
	/* ([^\\])\[a-zA-Z] only ever matches the literal text "[a-zA-Z]"
	 * after a non-backslash */
	for(i = 1; i + 8 <= n; i++) {
		if(buf[i-1] != '\\' && memcmp(buf + i, "[a-zA-Z]", 8) == 0) {
			memmove(buf + i + 3, buf + i + 8, n - i - 8 + 1);
			memcpy(buf + i, "...", 3);
			n = n - 8 + 3;
		}
	}
	/* split on [\\^$*+?.()|[\]{}] and take the longest part */
	start = 0;
	for(i = 0; i <= n; i++) {
		if(i == n || strchr("\\^$*+?.()|[]{}", buf[i])) {
			if(i - start > bestlen) {
				best = start;
				bestlen = i - start;
			}
			start = i + 1;
		}
	}
	if(bestlen > 1)
		ab_lower(out, buf + best, bestlen);
}

/** make a rule */
static struct adb_rule*
ab_rule_new(struct adb_list* l, const char* line, size_t linelen,
	const char* pattern, size_t patlen, const char* body, size_t bodylen)
{
	struct adb_rule* r = calloc(1, sizeof(*r) + linelen + 1 + patlen + 1 +
		bodylen + 1);
	if(!r) {
		l->nomem = 1;
		return NULL;
	}
	r->line = (char*)(r + 1);
	memcpy(r->line, line, linelen);
	r->line[linelen] = 0;
	r->pattern = r->line + linelen + 1;
	memcpy(r->pattern, pattern, patlen);
	r->pattern[patlen] = 0;
	r->body = r->pattern + patlen + 1;
	ab_lower(r->body, body, bodylen);
	r->bodylen = bodylen;
	return r;
}

/** collapse runs of '*' in a glob body (same match, fewer segments) */
static void
ab_collapse_stars(struct adb_rule* r)
{
	size_t i, o = 0;
	for(i = 0; i < r->bodylen; i++) {
		if(r->body[i] == '*' && o > 0 && r->body[o-1] == '*')
			continue;
		r->body[o++] = r->body[i];
	}
	r->body[o] = 0;
	r->bodylen = o;
}

/** set the longest literal of a glob body (no '*', no '^') */
static void
ab_set_literal(struct adb_rule* r)
{
	size_t i, start = 0, best = 0, bestlen = 0;
	for(i = 0; i <= r->bodylen; i++) {
		if(i == r->bodylen || r->body[i] == '*' || r->body[i] == '^') {
			if(i - start > bestlen) {
				best = start;
				bestlen = i - start;
			}
			start = i + 1;
		}
	}
	r->lit = r->body + best;
	r->litlen = bestlen;
}

/** parse a network rule line */
static void
ab_network_line(struct adb_list* l, char* s, size_t len)
{
	char text[ADBLOCK_MAX_LINE+1];
	char pat[ADBLOCK_MAX_LINE+1];
	char sc[ADBLOCK_MAX_LINE+8];
	char* t = text, *opts = NULL;
	size_t tlen, plen, i;
	uint32_t flags = 0;
	struct adb_opts* o = NULL;
	struct adb_rule* r;
	enum ab_optres res;

	if(l->untrusted && s[0] == '<') {
		/* markup (an HTML page), not a rule: no filter list has a
		 * rule that starts with '<' */
		l->st.skip_invalid++;
		l->garbage++;
		return;
	}
	memcpy(text, s, len);
	text[len] = 0;
	tlen = len;
	if(tlen >= 2 && t[0] == '@' && t[1] == '@') {
		flags |= R_ALLOW;
		t += 2;
		tlen -= 2;
	}
	/* a /regex/ (without "replace=") has no options */
	if(!(tlen >= 1 && t[0] == '/' && t[tlen-1] == '/' &&
		!strstr(t, "replace="))) {
		/* options from the last '$' not after a backslash */
		for(i = tlen; i-- > 0; ) {
			if(t[i] == '$' && (i == 0 || t[i-1] != '\\')) {
				t[i] = 0;
				opts = t + i + 1;
				tlen = i;
				break;
			}
		}
	}
	if(opts) {
		res = ab_parse_opts(opts, l->untrusted, &flags, &o);
		if(res == ab_opt_invalid) {
			l->st.skip_invalid++;
			l->garbage++;
			return;
		} else if(res == ab_opt_nondns) {
			l->st.skip_modifier++;
			return;
		} else if(res == ab_opt_unsupported) {
			l->st.skip_unsupported++;
			return;
		} else if(res == ab_opt_untrusted) {
			l->st.skip_untrusted++;
			return;
		} else if(res == ab_opt_nomem) {
			l->nomem = 1;
			return;
		}
	}
	/* "x/ *" is "x^" */
	memcpy(pat, t, tlen);
	plen = tlen;
	if(plen >= 2 && pat[plen-2] == '/' && pat[plen-1] == '*') {
		pat[plen-2] = '^';
		plen--;
	}
	pat[plen] = 0;
	/* too wide without a restriction */
	if(plen < 3 || strcmp(pat, "||") == 0 || strcmp(pat, "|") == 0 ||
		strcmp(pat, "*") == 0) {
		if(!o || !o->restricted) {
			ab_opts_free(o);
			l->st.skip_invalid++;
			l->garbage++;
			return;
		}
		if(strcmp(pat, "^") == 0) {
			/* matches nothing */
			ab_opts_free(o);
			l->st.skip_modifier++;
			return;
		}
	}
	if(plen == 0 || strcmp(pat, "||") == 0 || strcmp(pat, "|") == 0 ||
		strcmp(pat, "*") == 0) {
		if(!(r = ab_rule_new(l, s, len, pat, plen, "", 0))) {
			ab_opts_free(o);
			return;
		}
		r->flags = flags | R_MATCHALL;
		if(l->untrusted) {
			/* a match-all rule from a download is always too broad */
			ab_rule_free(r);
			ab_opts_free(o);
			l->st.skip_pattern++;
			return;
		}
	} else if(plen > 1 && pat[0] == '/' && pat[plen-1] == '/') {
		const char* err = NULL;
		struct adb_regex* re;
		if(l->untrusted && (l->domains_only ||
			l->st.regex >= ADB_PARTIAL_REGEX ||
			l->examined_regex >= ADB_EXAMINE_REGEX)) {
			/* trust: domains, or over the number of regex rules
			 * that are checked (and examined) */
			ab_opts_free(o);
			if(l->domains_only)
				l->st.skip_pattern++;
			else	l->st.skip_cap++;
			return;
		}
		if(l->untrusted) {
			l->examined_regex++;
			ab_regex_shortcut(pat + 1, plen - 2, sc);
			l->rx_cost = ab_rx_cost(pat + 1, plen - 2);
			if(strlen(sc) >= 4)
				l->rx_cost /= 4;
			if(l->rx_cost > ADB_PARTIAL_RXCOST ||
				l->rx_used + l->rx_cost > ADB_PARTIAL_RXBUDGET) {
				/* too costly on every query, by its shape, or
				 * with the ones kept before it */
				ab_opts_free(o);
				l->st.skip_cap++;
				verbose(VERB_ALGO, "adblock list %s: regex %s "
					"costs too much, not used", l->name, pat);
				return;
			}
		}
		re = adb_regex_compile(pat + 1, plen - 2, 1, &err);
		if(!re) {
			/* AdGuard keeps it, and it never matches */
			verbose(VERB_ALGO, "adblock list %s: regex %s not "
				"used: %s", l->name, pat, err ? err : "");
			ab_opts_free(o);
			l->st.skip_regex++;
			return;
		}
		ab_regex_shortcut(pat + 1, plen - 2, sc);
		if(!(r = ab_rule_new(l, s, len, pat, plen, sc, strlen(sc)))) {
			adb_regex_free(re);
			ab_opts_free(o);
			return;
		}
		r->flags = flags | R_REGEX;
		r->re = re;
		l->st.regex++;
	} else {
		const char* b = pat;
		size_t blen = plen;
		uint32_t f = flags;
		if(blen >= 2 && b[0] == '|' && b[1] == '|') {
			f |= R_DOUBLE | R_URL;
			b += 2;
			blen -= 2;
		} else if(b[0] == '|') {
			f |= R_START;
			b++;
			blen--;
		} else if(strncmp(b, "http://", 7) == 0 ||
			strncmp(b, "https://", 8) == 0 ||
			strncmp(b, "://", 3) == 0 ||
			(blen >= 4 && b[0] == '/' && b[blen-1] == '.')) {
			f |= R_URL;
		}
		if(blen > 0 && b[blen-1] == '|') {
			f |= R_END;
			blen--;
		}
		/* "||name^" and "||name^|": found by lookup */
		if((f & R_DOUBLE) && blen >= 2 && b[blen-1] == '^' &&
			!memchr(b, '*', blen-1) && !memchr(b, '^', blen-1) &&
			!memchr(b, '|', blen-1)) {
			if(l->untrusted && ab_wide_name(b, blen-1)) {
				/* a whole top-level domain or public suffix,
				 * from a download */
				ab_opts_free(o);
				l->st.skip_tld++;
				return;
			}
			if(!(r = ab_rule_new(l, s, len, pat, plen, b,
				blen-1))) {
				ab_opts_free(o);
				return;
			}
			r->flags = (f & (R_ALLOW|R_IMPORTANT|R_BADFILTER|
				R_END)) | R_DOMAIN;
			r->opts = o;
			r->next = l->dparse;
			l->dparse = r;
			l->ndomain++;
			l->st.domain++;
			goto taken;
		}
		if(l->untrusted && (l->domains_only ||
			l->st.patterns >= ADB_PARTIAL_SCAN ||
			l->examined_scan >= ADB_EXAMINE_SCAN ||
			ab_wild_count(b, blen) > ADB_PARTIAL_WILD ||
			blen > ADB_PARTIAL_PATLEN)) {
			/* trust: domains, or over the number of pattern rules
			 * that are checked (and examined) */
			ab_opts_free(o);
			if(l->domains_only)
				l->st.skip_pattern++;
			else	l->st.skip_cap++;
			return;
		}
		if(l->untrusted)
			l->examined_scan++;
		if(!(r = ab_rule_new(l, s, len, pat, plen, b, blen))) {
			ab_opts_free(o);
			return;
		}
		r->flags = f;
		ab_collapse_stars(r);
		ab_set_literal(r);
		l->st.patterns++;
	}
	if(l->untrusted && (l->domains_only || ab_rule_too_broad(l, r))) {
		/* a pattern or regex of a downloaded list that matches names
		 * no blocklist targets (random names, canaries, names under
		 * a top-level domain or public suffix it spells out) would
		 * block or allow far too much */
		if(r->flags & R_REGEX)
			l->st.regex--;
		else	l->st.patterns--;
		verbose(VERB_ALGO, "adblock list %s: rule %s %s, not used",
			l->name, r->pattern, l->domains_only ? "is a pattern "
			"(trust: domains)" : "is too broad");
		ab_rule_free(r);
		ab_opts_free(o);
		l->st.skip_pattern++;
		return;
	}
	if(l->untrusted && (r->flags & R_REGEX))
		l->rx_used += l->rx_cost;
	r->opts = o;
	if(!ab_add_scan(l, r)) {
		ab_rule_free(r);
		l->nomem = 1;
		return;
	}
taken:
	l->st.rules++;
	if(flags & R_ALLOW)
		l->st.exceptions++;
	if(flags & R_BADFILTER)
		l->st.badfilter++;
}

/** parse one line (terminated) */
static void
ab_line(struct adb_list* l, char* s, size_t len)
{
	l->st.lines++;
	/* the BOM of the first line */
	if(l->st.lines == 1 && len >= 3 && (uint8_t)s[0] == 0xef &&
		(uint8_t)s[1] == 0xbb && (uint8_t)s[2] == 0xbf) {
		s += 3;
		len -= 3;
	}
	while(len > 0 && ab_space((unsigned char)s[len-1]))
		s[--len] = 0;
	while(len > 0 && ab_space((unsigned char)s[0])) {
		s++;
		len--;
	}
	if(len == 0 || s[0] == '!') {
		l->st.comments++;
		return;
	}
	if(ab_cosmetic(s)) {
		l->st.cosmetic++;
		return;
	}
	if(s[0] == '#') {
		l->st.comments++;
		return;
	}
	if(ab_hosts_line(l, s, len))
		return;
	ab_network_line(l, s, len);
}

/** the line in the buffer is complete */
static void
ab_line_end(struct adb_list* l)
{
	if(l->toolong) {
		l->st.lines++;
		l->st.skip_long++;
		l->garbage++;
	} else {
		l->line[l->linelen] = 0;
		ab_line(l, l->line, l->linelen);
	}
	l->linelen = 0;
	l->toolong = 0;
	if(l->st.lines > ADB_MAX_LINES)
		ab_refuse(l, "has too many lines");
	if(l->st.rules + l->st.hosts > ADB_MAX_RULES)
		ab_refuse(l, "has too many rules");
}

int
adb_list_feed(struct adb_list* l, const uint8_t* data, size_t len)
{
	size_t i;
	if(l->nomem)
		return 0;
	if(l->refused[0])
		return 1; /* the rest does not matter */
	l->st.bytes += len;
	if(l->st.bytes > ADB_MAX_BYTES) {
		ab_refuse(l, "is larger than the size limit");
		return 1;
	}
	for(i = 0; i < len && !l->nomem && !l->refused[0]; i++) {
		uint8_t c = data[i];
		if(c == 0) {
			ab_refuse(l, "has NUL bytes (binary content)");
			break;
		}
		if(!l->started && l->st.bytes - len + i < 3 &&
			(c == 0xef || c == 0xbb || c == 0xbf))
			continue; /* the byte order mark */
		if(!l->started && !ab_space(c)) {
			/* not a filter list: an HTML page (a login or error
			 * page), JSON */
			l->started = 1;
			if(c == '<')
				ab_refuse(l, "is HTML, not a filter list");
			else if(c == '{')
				ab_refuse(l, "is JSON, not a filter list");
		}
		if(c == '\n') {
			ab_line_end(l);
			continue;
		}
		if(l->toolong)
			continue;
		if(l->linelen >= ADBLOCK_MAX_LINE) {
			l->toolong = 1;
			continue;
		}
		l->line[l->linelen++] = (char)c;
	}
	return !l->nomem;
}

/** smallest power of two at least n*2, mask */
static uint32_t
ab_mask_for(size_t n)
{
	uint32_t m = 16;
	while(m < n*2 && m < 0x40000000)
		m <<= 1;
	return m - 1;
}

int
adb_list_finish(struct adb_list* l, struct adblock_stats* stats)
{
	struct adb_rule* r, *next;
	struct adb_host* h, *hnext;
	if(!l->finished) {
		if(!l->refused[0] && (l->linelen > 0 || l->toolong))
			ab_line_end(l);
		l->finished = 1;
		if(!l->nomem) {
			l->dmask = ab_mask_for(l->ndomain);
			l->dbuckets = calloc((size_t)l->dmask + 1,
				sizeof(*l->dbuckets));
			l->hmask = ab_mask_for(l->nhost);
			l->hbuckets = calloc((size_t)l->hmask + 1,
				sizeof(*l->hbuckets));
			if(!l->dbuckets || !l->hbuckets)
				l->nomem = 1;
		}
		for(r = l->dparse; r && !l->nomem; r = next) {
			uint32_t b = ab_hash(r->body, r->bodylen, l->key) &
				l->dmask;
			next = r->next;
			r->next = l->dbuckets[b];
			l->dbuckets[b] = r;
		}
		if(!l->nomem)
			l->dparse = NULL;
		for(h = l->hparse; h && !l->nomem; h = hnext) {
			uint32_t b = ab_hash(h->name, h->len, l->key) &
				l->hmask;
			hnext = h->next;
			h->next = l->hbuckets[b];
			l->hbuckets[b] = h;
		}
		if(!l->nomem)
			l->hparse = NULL;
	}
	ab_probes_free(l);
	if(stats)
		*stats = l->st;
	if(l->nomem)
		log_err("adblock list %s: out of memory", l->name);
	return !l->nomem;
}

void
adb_list_delete(struct adb_list* l)
{
	size_t i;
	struct adb_rule* r, *rn;
	struct adb_host* h, *hn;
	if(!l)
		return;
	ab_probes_free(l);
	for(r = l->dparse; r; r = rn) {
		rn = r->next;
		ab_rule_free(r);
	}
	if(l->dbuckets) {
		for(i = 0; i <= l->dmask; i++)
			for(r = l->dbuckets[i]; r; r = rn) {
				rn = r->next;
				ab_rule_free(r);
			}
		free(l->dbuckets);
	}
	for(i = 0; i < l->nscan; i++)
		ab_rule_free(l->scan[i]);
	free(l->scan);
	for(h = l->hparse; h; h = hn) {
		hn = h->next;
		free(h);
	}
	if(l->hbuckets) {
		for(i = 0; i <= l->hmask; i++)
			for(h = l->hbuckets[i]; h; h = hn) {
				hn = h->next;
				free(h);
			}
		free(l->hbuckets);
	}
	free(l->name);
	free(l);
}

size_t
adb_list_count(struct adb_list* l)
{
	return l->st.rules + l->st.hosts;
}

/* -------------------------------------------------------------- match */

/** the restrictions of a rule allow it for this request */
static int
ab_applies(struct adb_rule* r, struct adb_ctx* c)
{
	struct adb_opts* o = r->opts;
	size_t i;
	if(!o || !o->restricted)
		return 1;
	if(o->n_dt_perm) {
		int in = 0;
		for(i = 0; i < o->n_dt_perm; i++)
			if(o->dt_perm[i] == c->type)
				in = 1;
		if(!in)
			return 0;
	}
	for(i = 0; i < o->n_dt_rest; i++)
		if(o->dt_rest[i] == c->type)
			return 0;
	if(o->ndeny) {
		if(c->is_ip)
			return 0;
		for(i = 0; i < o->ndeny; i++) {
			size_t dl = strlen(o->deny[i]);
			if((c->hlen == dl && memcmp(c->h, o->deny[i], dl) == 0)
				|| (c->hlen > dl && c->h[c->hlen-dl-1] == '.' &&
				memcmp(c->h + c->hlen - dl, o->deny[i], dl)
				== 0))
				return 0;
		}
	}
	if(o->n_cl_perm || o->n_cl_rest || o->n_name_perm) {
		int af = 0;
		uint8_t a[16];
		if(c->client && c->client->ss_family == AF_INET) {
			af = AF_INET;
			memcpy(a, &((struct sockaddr_in*)c->client)->sin_addr,
				4);
		} else if(c->client && c->client->ss_family == AF_INET6) {
			af = AF_INET6;
			memcpy(a, &((struct sockaddr_in6*)c->client)->
				sin6_addr, 16);
		}
		for(i = 0; af && i < o->n_cl_rest; i++)
			if(ab_cidr_match(&o->cl_rest[i], af, a))
				return 0;
		if(o->n_cl_perm || o->n_name_perm) {
			int in = 0;
			for(i = 0; af && !in && i < o->n_cl_perm; i++)
				if(ab_cidr_match(&o->cl_perm[i], af, a))
					in = 1;
			if(!in)
				return 0;
		}
	}
	return 1;
}

/**
 * Match one '*'-free segment of a glob at s[i], '^' being a separator or
 * the end. @return the end, or -1.
 */
static long
ab_seg_at(const char* seg, size_t seglen, const char* s, size_t n, size_t i)
{
	size_t k;
	for(k = 0; k < seglen; k++) {
		if(seg[k] == '^') {
			if(i < n && ab_sep((unsigned char)s[i]))
				i++;
			else if(i != n)
				return -1;
			/* else zero width at the end */
		} else {
			if(i >= n || s[i] != seg[k])
				return -1;
			i++;
		}
	}
	return (long)i;
}

/** the leftmost place p >= i where the segment matches; its end, or -1 */
static long
ab_seg_find(const char* seg, size_t seglen, const char* s, size_t n,
	size_t i, size_t* where)
{
	size_t p;
	for(p = i; p <= n; p++) {
		long e;
		if(seglen > 0 && seg[0] != '^') {
			/* skip to the next place the first character is */
			const char* q;
			if(p >= n)
				return -1;
			q = memchr(s + p, seg[0], n - p);
			if(!q)
				return -1;
			p = (size_t)(q - s);
		}
		if((e = ab_seg_at(seg, seglen, s, n, p)) >= 0) {
			*where = p;
			return e;
		}
	}
	return -1;
}

/** does a segment match ending exactly at n, starting at or after i */
static int
ab_seg_at_end(const char* seg, size_t seglen, const char* s, size_t n,
	size_t i)
{
	/* only the '^' at the end of the segment can be zero width (at the
	 * end of s), so it covers seglen-k to seglen characters, k being
	 * the number of trailing '^' */
	size_t k = 0, len;
	while(k < seglen && seg[seglen-1-k] == '^')
		k++;
	for(len = seglen - k; len <= seglen; len++) {
		size_t p;
		if(len > n || n - len < i)
			continue;
		p = n - len;
		if(ab_seg_at(seg, seglen, s, n, p) == (long)n)
			return 1;
	}
	return 0;
}

/**
 * Match a glob body ('*' any run, '^' separator or end, other characters
 * literal) on s. With anchored, the first segment is at start; without,
 * it is searched from start. With end, the match ends at n.
 * The segments are matched leftmost: when the segments after the first
 * cannot match from where the leftmost first segment ends, they cannot
 * from any later place either, so the work is linear in the subject per
 * segment, not quadratic.
 * @param first_end: if not NULL, set to whether the first segment was
 *	found at all (for the caller's loop over anchored starts).
 */
static int
ab_glob(const char* body, size_t blen, const char* s, size_t n, size_t start,
	int anchored, int end)
{
	const char* star = memchr(body, '*', blen);
	size_t seglen = star ? (size_t)(star - body) : blen;
	size_t i, where = 0;
	long e;
	if(!star) {
		/* one segment */
		if(anchored) {
			e = ab_seg_at(body, seglen, s, n, start);
			return e >= 0 && (!end || e == (long)n);
		}
		if(end)
			return ab_seg_at_end(body, seglen, s, n, start);
		return ab_seg_find(body, seglen, s, n, start, &where) >= 0;
	}
	if(anchored)
		e = ab_seg_at(body, seglen, s, n, start);
	else	e = ab_seg_find(body, seglen, s, n, start, &where);
	if(e < 0)
		return 0;
	i = (size_t)e;
	body += seglen + 1;
	blen -= seglen + 1;
	/* the segments after a '*' */
	for(;;) {
		star = memchr(body, '*', blen);
		seglen = star ? (size_t)(star - body) : blen;
		if(!star) {
			if(end)
				return ab_seg_at_end(body, seglen, s, n, i);
			return seglen == 0 ||
				ab_seg_find(body, seglen, s, n, i, &where) >= 0;
		}
		if(seglen > 0) {
			if((e = ab_seg_find(body, seglen, s, n, i, &where)) < 0)
				return 0;
			i = (size_t)e;
		}
		body += seglen + 1;
		blen -= seglen + 1;
	}
}

/** find a byte string in another (portable memmem) */
static int
ab_contains(const char* s, size_t n, const char* lit, size_t litlen)
{
	const char* p = s, *e = s + n;
	if(litlen == 0)
		return 1;
	while(p + litlen <= e) {
		p = memchr(p, lit[0], (size_t)(e - p) - litlen + 1);
		if(!p)
			return 0;
		if(memcmp(p, lit, litlen) == 0)
			return 1;
		p++;
	}
	return 0;
}

/** does a scanned (glob) rule match */
static int
ab_glob_rule(struct adb_rule* r, struct adb_ctx* c)
{
	int end = (r->flags & R_END) != 0;
	const char* subj = (r->flags & R_URL) && !(r->flags & R_DOUBLE) ?
		c->url : c->h;
	size_t n = (r->flags & R_URL) && !(r->flags & R_DOUBLE) ?
		c->urllen : c->hlen;
	/* the pattern's longest literal must be in the subject (as
	 * urlfilter's shortcut; it is required, so this changes nothing) */
	if(r->litlen > 0 && !ab_contains(subj, n, r->lit, r->litlen))
		return 0;
	if(r->flags & R_DOUBLE) {
		/* on H: at 0, or after a '.' that only [a-z0-9_.-] precede,
		 * at least one */
		size_t s0;
		int multi = memchr(r->body, '*', r->bodylen) != NULL;
		for(s0 = 0; s0 < c->hlen; s0++) {
			if(s0 > 0) {
				if(!ab_prefixclass((unsigned char)c->h[s0-1]))
					break;
				if(c->h[s0-1] != '.' || s0 < 2)
					continue;
			}
			if(!multi) {
				if(ab_glob(r->body, r->bodylen, c->h, c->hlen, s0,
					1, end))
					return 1;
				continue;
			}
			/* with a '*': the first start where the first
			 * segment fits decides (a later start ends later) */
			{
				const char* st = memchr(r->body, '*',
					r->bodylen);
				size_t l0 = (size_t)(st - r->body);
				if(ab_seg_at(r->body, l0, c->h, c->hlen, s0) < 0)
					continue;
				return ab_glob(r->body, r->bodylen, c->h,
					c->hlen, s0, 1, end);
			}
		}
		return 0;
	}
	return ab_glob(r->body, r->bodylen, subj, n, 0,
		(r->flags & R_START) != 0, end);
}


/** does a scanned rule (pattern, regex, match-all) match, restrictions
 * aside */
static int
ab_scan_matches(struct adb_rule* r, struct adb_ctx* c)
{
	if(r->flags & R_MATCHALL)
		return 1;
	if(r->flags & R_REGEX) {
		int m;
		if(r->bodylen > 1 && !strstr(c->url, r->body))
			return 0;
		if(!*c->sc && !(*c->sc = adb_regex_scratch_create()))
			return 0;
		m = adb_regex_match(r->re, *c->sc, c->h, c->hlen);
		if(m < 0) {
			/* once per rule, not per query (a racy flag at worst
			 * logs it twice) */
			if(!r->limit_logged) {
				r->limit_logged = 1;
				log_warn("adblock: regex %s takes too long on %s, "
					"taken as no match (logged once)",
					r->pattern, c->h);
			}
			return 0;
		}
		return m;
	}
	return ab_glob_rule(r, c);
}

/** the priority level of a rule: 0 $important exception, 1 $important
 * block, 2 exception, 3 block */
static int
ab_level(struct adb_rule* r)
{
	return (r->flags & R_ALLOW) ? ((r->flags & R_IMPORTANT) ? 0 : 2) :
		((r->flags & R_IMPORTANT) ? 1 : 3);
}

/** add a hit; past the cap, the first rule of each level is still kept
 * (in over[]) so that an exception is never lost */
static void
ab_hit(struct adb_hit* hits, size_t* n, int* overflow, struct adb_rule* r,
	struct adb_list* l)
{
	if(*n < ADB_MAX_MATCHED) {
		hits[*n].r = r;
		hits[*n].l = l;
		(*n)++;
	} else {
		struct adb_hit* over = hits + ADB_MAX_MATCHED;
		int lv = ab_level(r);
		*overflow = 1;
		if(!(r->flags & R_BADFILTER) && !over[lv].r) {
			over[lv].r = r;
			over[lv].l = l;
		}
	}
}

/** the domain rules of a list that match */
static void
ab_domain_hits(struct adb_list* l, struct adb_ctx* c, struct adb_hit* hits,
	size_t* n, int* overflow)
{
	size_t s, e;
	if(l->ndomain == 0)
		return;
	/* starts: 0, and after a '.' that only [a-z0-9_.-] precede */
	for(s = 0; s < c->hlen; s++) {
		if(s > 0) {
			if(!ab_prefixclass((unsigned char)c->h[s-1]))
				break;
			if(c->h[s-1] != '.' || s < 2)
				continue;
		}
		/* ends: the end of H, or before a separator ('^') */
		for(e = s + 1; e <= c->hlen; e++) {
			uint32_t b;
			struct adb_rule* r;
			int at_end;
			if(e < c->hlen && !ab_sep((unsigned char)c->h[e]))
				continue;
			at_end = (e == c->hlen);
			b = ab_hash(c->h + s, e - s, l->key) & l->dmask;
			for(r = l->dbuckets[b]; r; r = r->next) {
				if(r->bodylen != e - s ||
					memcmp(r->body, c->h + s, e - s) != 0)
					continue;
				/* "^|": the '^' is the end, or the last
				 * character is the separator */
				if((r->flags & R_END) && !at_end &&
					e + 1 != c->hlen)
					continue;
				if(ab_applies(r, c))
					ab_hit(hits, n, overflow, r, l);
			}
		}
	}
}

/** are two rules the same for $badfilter (pattern text, exception,
 * $important, content types, $client, $ctag) */
static int
ab_same_key(struct adb_rule* a, struct adb_rule* b)
{
	const char* ca = a->opts && a->opts->canon ? a->opts->canon : "";
	const char* cb = b->opts && b->opts->canon ? b->opts->canon : "";
	return (a->flags & (R_ALLOW|R_IMPORTANT)) ==
		(b->flags & (R_ALLOW|R_IMPORTANT)) &&
		strcmp(a->pattern, b->pattern) == 0 && strcmp(ca, cb) == 0;
}

/** fill the match with a rule */
static void
ab_set_match(struct adblock_match* m, enum adblock_verdict v,
	struct adb_rule* r, struct adb_list* l, struct adb_ctx* c)
{
	m->verdict = v;
	snprintf(m->list, sizeof(m->list), "%s", l ? l->name : "");
	snprintf(m->rule, sizeof(m->rule), "%s", r ? r->line : "");
	snprintf(m->what, sizeof(m->what), "%s", c->h);
}

/** check a name against lists; m->verdict set */
static enum adblock_verdict
ab_eval(struct adb_list** lists, size_t num, struct adb_ctx* c,
	struct adblock_match* m)
{
	/* the hits, then one per level past the cap */
	struct adb_hit hits[ADB_MAX_MATCHED + 4];
	size_t n = 0, i, j, nb = 0;
	int overflow = 0;
	struct adb_rule* bkey = NULL;
	int bsame = 1;
	struct adb_hit* best[4] = {NULL, NULL, NULL, NULL};

	memset(m, 0, sizeof(*m));
	memset(hits + ADB_MAX_MATCHED, 0, 4 * sizeof(*hits));
	if(c->hlen == 0)
		return adblock_none;
	for(i = 0; i < num; i++) {
		struct adb_list* l = lists[i];
		ab_domain_hits(l, c, hits, &n, &overflow);
		for(j = 0; j < l->nscan; j++) {
			struct adb_rule* r = l->scan[j];
			if(ab_scan_matches(r, c) && ab_applies(r, c))
				ab_hit(hits, &n, &overflow, r, l);
		}
	}
	if(overflow)
		verbose(VERB_ALGO, "adblock: more than %d rules match %s, "
			"$badfilter is applied to the first ones",
			ADB_MAX_MATCHED, c->h);
	/* $badfilter: with one distinct matching badfilter rule, the
	 * rules it names are cancelled; with several different ones, a
	 * rule stays cancelled only if every one names it, which none
	 * can (urlfilter's filterNegatedRules) */
	for(i = 0; i < n; i++) {
		if(!(hits[i].r->flags & R_BADFILTER))
			continue;
		nb++;
		if(!bkey)
			bkey = hits[i].r;
		else if(!ab_same_key(bkey, hits[i].r))
			bsame = 0;
	}
	for(i = 0; i < n; i++) {
		struct adb_rule* r = hits[i].r;
		int level;
		if(r->flags & R_BADFILTER)
			continue;
		if(nb && bsame && !c->nobadfilter && ab_same_key(bkey, r))
			continue;
		level = ab_level(r);
		if(!best[level])
			best[level] = &hits[i];
	}
	for(i = 0; i < 4; i++)
		if(!best[i] && hits[ADB_MAX_MATCHED + i].r)
			best[i] = &hits[ADB_MAX_MATCHED + i];
	for(i = 0; i < 4; i++) {
		if(best[i]) {
			enum adblock_verdict v = (i == 0 || i == 2) ?
				adblock_allow : adblock_block;
			ab_set_match(m, v, best[i]->r, best[i]->l, c);
			return v;
		}
	}
	/* hosts rules: exact, case-sensitive */
	for(i = 0; i < num; i++) {
		struct adb_list* l = lists[i];
		struct adb_host* h;
		uint32_t b;
		if(l->nhost == 0)
			continue;
		b = ab_hash(c->h, c->hlen, l->key) & l->hmask;
		for(h = l->hbuckets[b]; h; h = h->next) {
			if(h->len != c->hlen || memcmp(h->name, c->h,
				c->hlen) != 0)
				continue;
			if(m->verdict != adblock_block) {
				char rule[300];
				char ip[64];
				(void)ab_ip_str(h->af, h->ip, ip, sizeof(ip));
				snprintf(rule, sizeof(rule), "%s %s", ip,
					h->name);
				m->verdict = adblock_block;
				snprintf(m->list, sizeof(m->list), "%s",
					l->name);
				snprintf(m->rule, sizeof(m->rule), "%s", rule);
				snprintf(m->what, sizeof(m->what), "%s", c->h);
			}
			if(h->af == AF_INET && m->nv4 < ADBLOCK_MAX_HOSTS_IP) {
				int k, dup = 0;
				for(k = 0; k < m->nv4; k++)
					if(memcmp(m->v4[k], h->ip, 4) == 0)
						dup = 1;
				if(!dup)
					memcpy(m->v4[m->nv4++], h->ip, 4);
			} else if(h->af == AF_INET6 &&
				m->nv6 < ADBLOCK_MAX_HOSTS_IP) {
				int k, dup = 0;
				for(k = 0; k < m->nv6; k++)
					if(memcmp(m->v6[k], h->ip, 16) == 0)
						dup = 1;
				if(!dup)
					memcpy(m->v6[m->nv6++], h->ip, 16);
			}
		}
	}
	return m->verdict;
}

/** is a wire name in a local zone of the daemon or of one of its views,
 * or in a forward or stub zone, other than one at the root; these are
 * looked up live, so zones added with unbound-control count too. A local
 * zone at the root does not count: local-data names under different
 * top-level domains, without a local-zone, make an implicit transparent
 * zone at the root, and that would turn off all blocking */
static int
ab_in_local_zone(struct adblock* ab, uint8_t* qname, size_t qname_len)
{
	struct local_zone* z = NULL;
	int labs, in = 0;
	if(!qname)
		return 0;
	labs = dname_count_labels(qname);
	if(ab->lz) {
		lock_rw_rdlock(&ab->lz->lock);
		z = local_zones_lookup(ab->lz, qname, qname_len, labs,
			LDNS_RR_CLASS_IN, 0, 0);
		in = z && z->namelabs > 1;
		lock_rw_unlock(&ab->lz->lock);
		if(in)
			return 1;
	}
	if(ab->views) {
		struct view* v;
		/* lock order: views, view, local zones */
		lock_rw_rdlock(&ab->views->lock);
		RBTREE_FOR(v, struct view*, &ab->views->vtree) {
			lock_rw_rdlock(&v->lock);
			if(v->local_zones) {
				lock_rw_rdlock(&v->local_zones->lock);
				z = local_zones_lookup(v->local_zones, qname,
					qname_len, labs, LDNS_RR_CLASS_IN, 0, 0);
				in = z && z->namelabs > 1;
				lock_rw_unlock(&v->local_zones->lock);
			}
			lock_rw_unlock(&v->lock);
			if(in)
				break;
		}
		lock_rw_unlock(&ab->views->lock);
		if(in)
			return 1;
	}
	if(ab->fwds) {
		struct delegpt* dp;
		lock_rw_rdlock(&ab->fwds->lock);
		dp = forwards_lookup(ab->fwds, qname, LDNS_RR_CLASS_IN, 1);
		in = dp && dp->namelabs > 1;
		lock_rw_unlock(&ab->fwds->lock);
		if(in)
			return 1;
	}
	if(ab->hints) {
		struct iter_hints_stub* st;
		lock_rw_rdlock(&ab->hints->lock);
		st = (struct iter_hints_stub*)name_tree_lookup(&ab->hints->tree,
			qname, qname_len, labs, LDNS_RR_CLASS_IN);
		in = st && st->dp && st->dp->namelabs > 1;
		lock_rw_unlock(&ab->hints->lock);
		if(in)
			return 1;
	}
	return 0;
}

/** is the name protected (equal to or under a protected name) */
static int
ab_protected(struct adblock* ab, const char* h, size_t hlen)
{
	size_t i;
	for(i = 0; i < ab->nprotect; i++) {
		size_t pl = ab->protect[i].len;
		const char* p = ab->protect[i].name;
		if(hlen == pl && memcmp(h, p, pl) == 0)
			return 1;
		if(hlen > pl && h[hlen-pl-1] == '.' &&
			memcmp(h + hlen - pl, p, pl) == 0)
			return 1;
	}
	return 0;
}

/** set up a context for a subject; url is a buffer of ADB_MAX_NAME+8 */
static void
ab_ctx(struct adb_ctx* c, const char* h, size_t hlen, char* url,
	int is_ip, uint16_t type, struct sockaddr_storage* client,
	socklen_t clientlen, struct adb_regex_scratch** sc)
{
	c->h = h;
	c->hlen = hlen;
	memcpy(url, "http://", 7);
	memcpy(url + 7, h, hlen);
	url[7 + hlen] = 0;
	c->url = url;
	c->urllen = 7 + hlen;
	{
		uint8_t a[16];
		/* $denyallow never matches an address text, whether it is an
		 * answer address or a query name that looks like one */
		c->is_ip = is_ip || ab_parse_ip(h, hlen, a) != 0;
	}
	c->type = type;
	c->client = client;
	c->clientlen = clientlen;
	c->sc = sc;
	c->nobadfilter = 0;
}

/* ------------------------------------------ breadth of downloaded rules */

/** add a probe name */
static void
ab_probe_add(struct adb_list* l, const char* name, int is_ip)
{
	if(l->nprobe >= l->probe_cap) {
		log_assert(0); /* the probe tables grew past the allocation */
		return;
	}
	snprintf(l->probe + l->nprobe*ADB_PROBE_W, ADB_PROBE_W, "%s", name);
	l->probe_ip[l->nprobe] = (uint8_t)is_ip;
	l->nprobe++;
}

/** a probe name under a suffix, of shape k */
static void
ab_probe_name(uint32_t* st, char* out, size_t outlen, const char* suffix,
	int k)
{
	char lab[64], lab2[64], lab3[64];
	ab_prng_label(st, lab, 2 + (int)(ab_prng(st) % 19));
	ab_prng_label(st, lab2, 1 + (int)(ab_prng(st) % 8));
	ab_prng_label(st, lab3, 1 + (int)(ab_prng(st) % 12));
	switch(k % 6) {
	case 0: snprintf(out, outlen, "%s.%s", lab, suffix); break;
	case 1: snprintf(out, outlen, "www.%s.%s", lab, suffix); break;
	case 2: snprintf(out, outlen, "%s.%s.%s", lab2, lab, suffix); break;
	case 3: snprintf(out, outlen, "%s-%s.%s", lab, lab2, suffix); break;
	case 4: snprintf(out, outlen, "%s.%s.%s.%s", lab3, lab2, lab,
		suffix); break;
	default: snprintf(out, outlen, "%s%u.%s", lab,
		(unsigned)(ab_prng(st) % 1000), suffix); break;
	}
}

/** is an IPv4 address special (not public unicast) */
static int
ab_ip4_special(unsigned a, unsigned b, unsigned c)
{
	return a == 0 || a == 10 || a == 127 || a >= 224 ||
		(a == 100 && b >= 64 && b < 128) || (a == 169 && b == 254) ||
		(a == 172 && b >= 16 && b < 32) || (a == 192 && b == 168) ||
		(a == 192 && b == 0 && (c == 0 || c == 2)) ||
		(a == 198 && (b == 18 || b == 19)) ||
		(a == 198 && b == 51 && c == 100) ||
		(a == 203 && b == 0 && c == 113);
}

/** make the probes. Names: random names under many top-level domains and
 * public suffixes, under all two-letter labels and common generic
 * top-level domains, common service labels (www, mail, api, downloads..)
 * on random names, long names, deep names, reverse names. Addresses: one
 * in every public IPv4 /8, one in every IPv6 /12 of 2000::/3, and the
 * documentation addresses. @return 0 on malloc failure */
static int
ab_probes_make(struct adb_list* l)
{
	static const char* tlds[] = {"com", "net", "org", "io", "de", "ru",
		"co.uk", "xyz", "info", "cn", "app", "dev", "fr", "uk", "jp",
		"br", "in", "it", "nl", "au", "es", "pl", "ca", "eu", "ch",
		"se", "us", "me", "tv", "co", "ae", "sa", "tr", "kr", "mx",
		"edu", "gov", "cloud", "top", "online", "site", "shop", "club",
		"biz", "fi", "no", "dk", "pt", "gr", "be", "at", "nz", "za",
		"ar", "cl", "id", "vn", "th", "my", "sg", "hk", "tw", "ua",
		"kz", "ir", "pk", "ng", "eg", "cz", "hu", "ro", "il", "ie",
		"com.au", "co.jp", "com.br", "co.in", "com.cn", "co.za",
		"org.uk", "ac.uk", "gov.uk", "com.tr", "com.mx", "ne.jp",
		"github.io", "blogspot.com", "herokuapp.com", "azurewebsites.net",
		"cloudfront.net", "amazonaws.com", NULL};
	/* generic top-level domains in common use */
	static const char* gtlds[] = {"com", "net", "org", "info", "biz",
		"pro", "name", "mobi", "app", "dev", "page", "cloud", "online",
		"site", "website", "web", "store", "shop", "tech", "space",
		"live", "life", "world", "today", "news", "blog", "media",
		"digital", "email", "network", "systems", "solutions",
		"services", "support", "center", "group", "company", "agency",
		"studio", "design", "art", "fun", "games", "game", "club", "vip",
		"xyz", "top", "icu", "work", "win", "bid", "loan", "men",
		"click", "link", "cfd", "sbs", "rest", "bond", "monster",
		"quest", "buzz", "cyou", "best", "fit", "lol", "host", "press",
		"wiki", "academy", "education", "school", "university", "edu",
		"gov", "mil", "int", "arpa", "global", "asia", "africa", "berlin",
		"london", "nyc", "paris", "tokyo", "moscow", "amsterdam", "bank",
		"insurance", "finance", "money", "capital", "health", "care",
		"clinic", "law", "legal", "realestate", "house", "home", "land",
		"city", "town", "zone", "one", "plus", "run", "ltd", "inc", "llc",
		"travel", "aero", "jobs", "career", "coop", "museum", "photo",
		"pics", "video", "tv", "music", "radio", "film", "movie", "show",
		"chat", "social", "dating", "love", "sex", "porn", "xxx", "adult",
		"bet", "casino", "poker", "lotto", "trade", "market", "deals",
		"sale", "coupons", "cheap", "free", "download", "software",
		"app", "codes", "tools", "build", "engineer", "science", "eco",
		"green", "energy", "gold", "kim", "ren", "wang", "xin", "shop",
		"ink", "pw", "ws", "cc", "io", "ai", "gg", "ly", "me", "to",
		NULL};
	/* labels that real services use, put on random names */
	static const char* labels[] = {"www", "mail", "smtp", "imap", "pop",
		"mx", "api", "app", "apps", "cdn", "static", "assets", "img",
		"images", "media", "video", "login", "auth", "accounts",
		"account", "secure", "id", "sso", "shop", "store", "news",
		"blog", "docs", "support", "help", "download", "downloads",
		"update", "updates", "upload", "uploads", "m", "mobile",
		"portal", "web", "my", "admin", "dev", "beta", "staging", "vpn",
		"remote", "files", "drive", "cloud", "storage", "backup", "git",
		"ci", "status", "time", "ntp", "dns", "ns1", "ns2", "gateway",
		"proxy", "edge", "origin", "push", "sync", "search", "maps",
		"pay", "payments", "checkout", "cart", "music", "tv", "live",
		"stream", "chat", "meet", "calendar", "contacts", "photos",
		"play", "games", "connect", "service", "services", "data",
		NULL};
	static const char* docips[] = {"192.0.2.1", "192.0.2.254",
		"198.51.100.7", "203.0.113.9", "2001:db8::1",
		"2001:db8:1234::42", NULL};
	size_t ntld = 0, n, i, k;
	uint32_t st = 0x9e3779b9;
	char name[ADB_PROBE_W], lab[64], lab2[64];
	if(l->probe)
		return 1;
	while(tlds[ntld])
		ntld++;
	n = ADB_PROBE_RANDOM + 26*26 + 256 + 256 + 6*100 + 32 + 224 + 512 +
		64;
	l->probe = calloc(n, ADB_PROBE_W);
	l->probe_ip = calloc(n, 1);
	if(!l->probe || !l->probe_ip) {
		ab_probes_free(l);
		return 0;
	}
	l->probe_cap = n;
	for(i = 0; docips[i]; i++)
		ab_probe_add(l, docips[i], 1);
	/* random names of several shapes under many suffixes */
	for(i = 0; i < ADB_PROBE_RANDOM; i++) {
		ab_probe_name(&st, name, sizeof(name), tlds[i % ntld],
			(int)(i / ntld));
		ab_probe_add(l, name, 0);
	}
	/* every two-letter label, as a country code top-level domain */
	for(i = 0; i < 26*26; i++) {
		char cc[3];
		cc[0] = (char)('a' + i/26);
		cc[1] = (char)('a' + i%26);
		cc[2] = 0;
		ab_probe_name(&st, name, sizeof(name), cc, (int)i);
		ab_probe_add(l, name, 0);
	}
	/* generic top-level domains */
	for(i = 0; gtlds[i] && l->nprobe < n - 64; i++) {
		ab_probe_name(&st, name, sizeof(name), gtlds[i], (int)i);
		ab_probe_add(l, name, 0);
	}
	/* service labels on random names under the main top-level domains
	 * (||api.*.com^ is as broad as ||api.*^ for most names) */
	for(i = 0; labels[i] && l->nprobe < n - 64; i++) {
		static const char* main[] = {"com", "net", "org", "io", "de",
			"co.uk", NULL};
		for(k = 0; main[k] && l->nprobe < n - 64; k++) {
			ab_prng_label(&st, lab, 3 + (int)(ab_prng(&st) % 12));
			snprintf(name, sizeof(name), "%s.%s.%s", labels[i], lab,
				main[k]);
			ab_probe_add(l, name, 0);
		}
	}
	for(i = 0; labels[i] && l->nprobe < n - 64; i++) {
		ab_prng_label(&st, lab, 3 + (int)(ab_prng(&st) % 12));
		snprintf(name, sizeof(name), "%s.%s.%s", labels[i], lab,
			tlds[ab_prng(&st) % ntld]);
		ab_probe_add(l, name, 0);
		ab_prng_label(&st, lab2, 2 + (int)(ab_prng(&st) % 6));
		snprintf(name, sizeof(name), "%s.%s.%s.%s", lab2, labels[i],
			lab, tlds[ab_prng(&st) % ntld]);
		ab_probe_add(l, name, 0);
	}
	/* long names (up to 250) and deep names (up to 14 labels) */
	for(i = 0; i < 16; i++) {
		size_t want = 60 + (size_t)i*12, len = 0;
		name[0] = 0;
		while(len + 20 < want) {
			ab_prng_label(&st, lab, 8 + (int)(ab_prng(&st) % 12));
			len += (size_t)snprintf(name + len, sizeof(name) - len,
				"%s.", lab);
		}
		snprintf(name + len, sizeof(name) - len, "%s",
			tlds[ab_prng(&st) % ntld]);
		ab_probe_add(l, name, 0);
	}
	for(i = 0; i < 16; i++) {
		size_t len = 0, depth = 7 + i % 8;
		name[0] = 0;
		for(k = 0; k < depth; k++) {
			ab_prng_label(&st, lab, 1 + (int)(ab_prng(&st) % 5));
			len += (size_t)snprintf(name + len, sizeof(name) - len,
				"%s.", lab);
		}
		snprintf(name + len, sizeof(name) - len, "%s",
			tlds[ab_prng(&st) % ntld]);
		ab_probe_add(l, name, 0);
	}
	/* reverse names: ip6.arpa and in-addr.arpa */
	for(i = 0; i < 8; i++) {
		size_t len = 0;
		/* nibbles a-f: a rule on a short run of digits (an IPv4
		 * /24 as ||1.1.1.*^) does not hit these by chance */
		for(k = 0; k < 32; k++)
			len += (size_t)snprintf(name + len, sizeof(name) - len,
				"%c.", 'a' + (int)(ab_prng(&st) % 6));
		snprintf(name + len, sizeof(name) - len, "ip6.arpa");
		ab_probe_add(l, name, 0);
		{
			unsigned o1 = ab_prng(&st) % 256, o2 = ab_prng(&st) % 256,
				o3 = ab_prng(&st) % 256, o4 = 1 + ab_prng(&st) % 223;
			snprintf(name, sizeof(name), "%u.%u.%u.%u.in-addr.arpa",
				o1, o2, o3, o4);
			ab_probe_add(l, name, 0);
		}
	}
	/* one public address in every IPv4 /8 */
	for(i = 1; i < 224; i++) {
		unsigned b, c, d, tries = 0;
		do {
			b = ab_prng(&st) % 256;
			c = ab_prng(&st) % 256;
			d = 1 + ab_prng(&st) % 254;
		} while(ab_ip4_special((unsigned)i, b, c) && ++tries < 64);
		if(ab_ip4_special((unsigned)i, b, c))
			continue;
		snprintf(name, sizeof(name), "%u.%u.%u.%u", (unsigned)i, b, c,
			d);
		ab_probe_add(l, name, 1);
	}
	/* one address in every IPv6 /12 of 2000::/3 */
	for(i = 0; i < 512; i++) {
		uint8_t a6[16];
		for(k = 0; k < 16; k++)
			a6[k] = (uint8_t)ab_prng(&st);
		a6[0] = (uint8_t)(0x20 | (i >> 4));
		a6[1] = (uint8_t)(((i & 0x0f) << 4) | (a6[1] & 0x0f));
		if(a6[0] == 0x20 && a6[1] == 0x01 && a6[2] == 0x0d &&
			a6[3] == 0xb8)
			continue; /* documentation, a probe already */
		if(!inet_ntop(AF_INET6, a6, name, sizeof(name)))
			continue;
		ab_probe_add(l, name, 1);
	}
	return 1;
}

/** does a rule match a probe name (restrictions aside) */
static int
ab_rule_hits(struct adb_list* l, struct adb_rule* r, const char* name,
	int is_ip)
{
	char url[ADB_MAX_NAME+8];
	struct adb_ctx c;
	size_t len = strlen(name);
	if(len == 0 || len >= ADB_MAX_NAME)
		return 0;
	if(r->flags & R_REGEX) {
		/* a regex that needs more than the probe limit on a name is
		 * as costly as it is broad: dropped, not logged per rule */
		if(!l->probe_sc) {
			if(!(l->probe_sc = adb_regex_scratch_create())) {
				l->nomem = 1;
				return 1;
			}
			adb_regex_scratch_limit(l->probe_sc,
				ADB_PROBE_MATCH_LIMIT);
		}
		return adb_regex_match(r->re, l->probe_sc, name, len) != 0;
	}
	ab_ctx(&c, name, len, url, is_ip, LDNS_RR_TYPE_A, NULL, 0,
		&l->probe_sc);
	return ab_scan_matches(r, &c) == 1;
}

/** probes under the suffixes the rule spells out: for every run of name
 * characters in its text, every tail of it after a '.' that is a
 * top-level domain or public suffix. ".fi^" gets random names
 * under fi, "/\.top$/" under top. @return 1 if one of them matches */
static int
ab_rule_hits_suffixes(struct adb_list* l, struct adb_rule* r)
{
	char txt[ADBLOCK_MAX_LINE+1], name[ADB_PROBE_W];
	size_t n = 0, i, j, start, nsuffix = 0;
	const char* p = r->pattern;
	/* lowercase, "\." as ".", everything else not of a name a break */
	for(i = 0; p[i] && n < sizeof(txt)-1; i++) {
		char ch = (char)tolower((unsigned char)p[i]);
		if(ch == '\\' && p[i+1] == '.') {
			txt[n++] = '.';
			i++;
		} else if((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')
			|| ch == '-' || ch == '.' || ch == '_')
			txt[n++] = ch;
		else	txt[n++] = ' ';
	}
	txt[n] = 0;
	for(i = 0; i < n && nsuffix < ADB_PROBE_MAX_SUFFIX; i = j) {
		while(i < n && txt[i] == ' ')
			i++;
		for(j = i; j < n && txt[j] != ' '; j++)
			;
		if(j == i)
			break;
		/* the run is txt[i..j); its tails after each '.' */
		for(start = i; start < j && nsuffix < ADB_PROBE_MAX_SUFFIX;
			start++) {
			size_t sl;
			const char* s;
			uint32_t st = 0x85ebca6b;
			int k;
			/* a tail after a '.': a probe made of the run
			 * itself would contain the rule's own text */
			if(start == i || txt[start-1] != '.')
				continue;
			s = txt + start;
			sl = j - start;
			while(sl > 0 && s[sl-1] == '.')
				sl--;
			if(sl == 0 || s[0] == '.' || sl >= 64 ||
				!ab_wide_name(s, sl))
				continue;
			nsuffix++;
			{
				char suffix[64];
				memcpy(suffix, s, sl);
				suffix[sl] = 0;
				for(k = 0; k < 12; k++) {
					ab_probe_name(&st, name, sizeof(name),
						suffix, k);
					if(ab_rule_hits(l, r, name, 0))
						return 1;
				}
			}
		}
	}
	return 0;
}

static int
ab_rule_too_broad(struct adb_list* l, struct adb_rule* r)
{
	size_t i;
	if(!ab_probes_make(l)) {
		l->nomem = 1;
		return 1;
	}
	for(i = 0; i < ADB_NCANARY; i++)
		if(ab_rule_hits(l, r, l->canary[i], 0))
			return 1;
	for(i = 0; i < l->nprobe; i++)
		if(ab_rule_hits(l, r, l->probe + i*ADB_PROBE_W,
			l->probe_ip[i]))
			return 1;
	return ab_rule_hits_suffixes(l, r);
}

/** check a name with the engine (lock held), not if protected */
static enum adblock_verdict
ab_check_name(struct adblock* ab, const char* h, size_t hlen, int is_ip,
	uint16_t type, struct sockaddr_storage* client, socklen_t clientlen,
	struct adb_regex_scratch** sc, struct adblock_match* m)
{
	char url[ADB_MAX_NAME+8];
	struct adb_ctx c;
	if(!is_ip && ab_protected(ab, h, hlen)) {
		memset(m, 0, sizeof(*m));
		return adblock_none;
	}
	ab_ctx(&c, h, hlen, url, is_ip, type, client, clientlen, sc);
	return ab_eval(ab->lists, ab->num, &c, m);
}

enum adblock_verdict
adblock_check_query(struct adblock* ab, struct query_info* qinfo,
	struct sockaddr_storage* client, socklen_t clientlen,
	struct adb_regex_scratch** sc, struct adblock_match* m)
{
	char h[ADB_MAX_NAME];
	size_t hlen;
	enum adblock_verdict v;
	memset(m, 0, sizeof(*m));
	if(!ab || qinfo->qclass != LDNS_RR_CLASS_IN)
		return adblock_none;
	hlen = ab_name_str(qinfo->qname, qinfo->qname_len, h, sizeof(h));
	if(hlen == 0)
		return adblock_none;
	lock_rw_rdlock(&ab->lock);
	if(ab->num == 0 || ab_in_local_zone(ab, qinfo->qname,
		qinfo->qname_len)) {
		lock_rw_unlock(&ab->lock);
		return adblock_none;
	}
	v = ab_check_name(ab, h, hlen, 0, qinfo->qtype, client, clientlen,
		sc, m);
	lock_rw_unlock(&ab->lock);
	return v;
}

/** check the address hints of an HTTPS record; @return 1 if blocked */
static int
ab_check_https(struct adblock* ab, uint8_t* d, size_t len,
	struct sockaddr_storage* client, socklen_t clientlen,
	struct adb_regex_scratch** sc, struct adblock_match* m)
{
	size_t p, nl;
	if(len < 3)
		return 0;
	/* priority, target name */
	p = 2;
	if((nl = dname_valid(d + p, len - p)) == 0)
		return 0;
	p += nl;
	while(p + 4 <= len) {
		uint16_t key = sldns_read_uint16(d + p);
		uint16_t vl = sldns_read_uint16(d + p + 2);
		size_t k;
		p += 4;
		if(p + vl > len)
			return 0;
		if(key == 4 || key == 6) {
			size_t al = key == 4 ? 4 : 16;
			for(k = 0; k + al <= vl; k += al) {
				char ip[64];
				size_t il = ab_ip_str(key == 4 ? AF_INET :
					AF_INET6, d + p + k, ip, sizeof(ip));
				if(il && ab_check_name(ab, ip, il, 1,
					LDNS_RR_TYPE_HTTPS, client, clientlen,
					sc, m) == adblock_block)
					return 1;
			}
		}
		p += vl;
	}
	return 0;
}

int
adblock_check_reply(struct adblock* ab, struct query_info* qinfo,
	struct reply_info* rep, struct sockaddr_storage* client,
	socklen_t clientlen, struct adb_regex_scratch** sc,
	struct adblock_match* m)
{
	char h[ADB_MAX_NAME];
	size_t hlen, i, j;
	enum adblock_verdict v;
	memset(m, 0, sizeof(*m));
	if(!ab || !rep || qinfo->qclass != LDNS_RR_CLASS_IN)
		return 0;
	hlen = ab_name_str(qinfo->qname, qinfo->qname_len, h, sizeof(h));
	if(hlen == 0)
		return 0;
	lock_rw_rdlock(&ab->lock);
	if(ab->num == 0 || ab_protected(ab, h, hlen) ||
		ab_in_local_zone(ab, qinfo->qname, qinfo->qname_len)) {
		/* a protected name is not blocked by its answer either */
		lock_rw_unlock(&ab->lock);
		return 0;
	}
	v = ab_check_name(ab, h, hlen, 0, qinfo->qtype, client, clientlen,
		sc, m);
	if(v != adblock_none) {
		/* an exception on the name: no answer check; a block (the
		 * lists changed after the question was checked) blocks */
		lock_rw_unlock(&ab->lock);
		return v == adblock_block;
	}
	for(i = 0; i < rep->an_numrrsets; i++) {
		struct ub_packed_rrset_key* k = rep->rrsets[i];
		struct packed_rrset_data* d = (struct packed_rrset_data*)
			k->entry.data;
		uint16_t t = ntohs(k->rk.type);
		for(j = 0; j < d->count; j++) {
			uint8_t* rd = d->rr_data[j] + 2;
			size_t rl = d->rr_len[j] >= 2 ? d->rr_len[j] - 2 : 0;
			char s[ADB_MAX_NAME];
			size_t sl = 0;
			int is_ip = 1;
			if(t == LDNS_RR_TYPE_CNAME) {
				if(dname_valid(rd, rl) == 0)
					continue;
				sl = ab_name_str(rd, rl, s, sizeof(s));
				is_ip = 0;
			} else if(t == LDNS_RR_TYPE_A && rl == 4) {
				sl = ab_ip_str(AF_INET, rd, s, sizeof(s));
			} else if(t == LDNS_RR_TYPE_AAAA && rl == 16) {
				sl = ab_ip_str(AF_INET6, rd, s, sizeof(s));
			} else if(t == LDNS_RR_TYPE_HTTPS) {
				if(ab_check_https(ab, rd, rl, client,
					clientlen, sc, m)) {
					lock_rw_unlock(&ab->lock);
					m->nv4 = m->nv6 = 0;
					return 1;
				}
				continue;
			} else continue;
			if(sl == 0)
				continue;
			if(ab_check_name(ab, s, sl, is_ip, t, client,
				clientlen, sc, m) == adblock_block) {
				lock_rw_unlock(&ab->lock);
				m->nv4 = m->nv6 = 0;
				return 1;
			}
		}
	}
	lock_rw_unlock(&ab->lock);
	memset(m, 0, sizeof(*m));
	return 0;
}

/* --------------------------------------------------------- validation */

/** check a canary name against a list; @return 1 if the list blocks it
 * or lets it through with an exception (and why) */
static int
ab_canary(struct adb_list* l, const char* name, int is_ip,
	const uint16_t* types, size_t ntypes, struct adb_regex_scratch** sc,
	char* why, size_t whylen)
{
	char url[ADB_MAX_NAME+8];
	struct adb_ctx c;
	struct adblock_match m;
	size_t i;
	for(i = 0; i < ntypes; i++) {
		enum adblock_verdict v;
		ab_ctx(&c, name, strlen(name), url, is_ip, types[i], NULL, 0,
			sc);
		c.nobadfilter = 1;
		v = ab_eval(&l, 1, &c, &m);
		if(v != adblock_none) {
			char tp[16];
			sldns_wire2str_type_buf(types[i], tp, sizeof(tp));
			snprintf(why, whylen, "it %s %s (as %s), which no real "
				"blocklist does, by rule: %s",
				v == adblock_block ? "blocks" :
				"has an exception for", name, tp, m.rule);
			return 1;
		}
	}
	return 0;
}

/**
 * Check that no regex rule backtracks to its limit on names made to be
 * slow (long runs of one character, of digits, of short labels). This
 * counts PCRE2 steps, not time, so the outcome does not depend on the
 * machine or its load.
 */
static int
ab_regex_cost(struct adb_list* l, struct adb_regex_scratch** sc, char* why,
	size_t whylen)
{
	char subj[8][300];
	size_t i, k;
	int ns = 0;
	memset(subj, 0, sizeof(subj));
	memset(subj[ns++], 'a', 250);
	memset(subj[ns++], '1', 250);
	memset(subj[ns], 'a', 240);
	memcpy(subj[ns++] + 240, ".cx.com", 7);
	for(k = 0; k < 125; k++)
		memcpy(subj[ns] + 2*k, "a.", 2);
	subj[ns++][249] = 0;
	for(k = 0; k < 62; k++)
		memcpy(subj[ns] + 4*k, "1.2.", 4);
	ns++;
	for(k = 0; k < 250; k++)
		subj[ns][k] = (k % 2) ? '-' : 'x';
	ns++;
	if(!*sc && !(*sc = adb_regex_scratch_create()))
		return 1;
	for(i = 0; i < l->nscan; i++) {
		struct adb_rule* r = l->scan[i];
		if(!(r->flags & R_REGEX))
			continue;
		for(k = 0; k < (size_t)ns; k++) {
			if(adb_regex_match(r->re, *sc, subj[k],
				strlen(subj[k])) < 0) {
				snprintf(why, whylen, "its regex rule %s "
					"backtracks too long on a crafted name "
					"(a client could slow every query)",
					r->pattern);
				return 0;
			}
		}
	}
	return 1;
}

int
adblock_validate_list(struct adblock* ab, struct adb_list* l, char* why,
	size_t whylen)
{
	static const char* fixed[] = {"example.com", "example.net",
		"example.org", "www.example.com", "1.0.0.127.in-addr.arpa",
		"8.8.8.8.in-addr.arpa", NULL};
	static const char* ips[] = {"192.0.2.1", "192.0.2.254",
		"198.51.100.7", "203.0.113.9", "2001:db8::1",
		"2001:db8:1234::42", NULL};
	static const uint16_t ntypes[] = {LDNS_RR_TYPE_A, LDNS_RR_TYPE_AAAA,
		LDNS_RR_TYPE_HTTPS, LDNS_RR_TYPE_TXT, LDNS_RR_TYPE_CNAME,
		LDNS_RR_TYPE_MX, LDNS_RR_TYPE_PTR};
	static const uint16_t itypes[] = {LDNS_RR_TYPE_A, LDNS_RR_TYPE_AAAA,
		LDNS_RR_TYPE_HTTPS};
	struct adb_regex_scratch* sc = NULL;
	size_t i, count = adb_list_count(l), nonrule, nregex = 0;
	int ok = 0;

	(void)ab;
	why[0] = 0;
	if(l->nomem) {
		snprintf(why, whylen, "out of memory");
		return 0;
	}
	if(l->refused[0]) {
		snprintf(why, whylen, "it %s", l->refused);
		return 0;
	}
	nonrule = l->garbage + count;
	if(l->garbage > 0 && l->garbage > ADB_MAX_GARBAGE * (double)nonrule) {
		snprintf(why, whylen, "%u of its %u rule lines cannot be "
			"parsed, it does not look like a filter list",
			(unsigned)l->garbage, (unsigned)nonrule);
		return 0;
	}
	if(count == 0) {
		snprintf(why, whylen, "it has no usable rule");
		return 0;
	}
	for(i = 0; i < l->nscan; i++)
		if(l->scan[i]->flags & R_REGEX)
			nregex++;
	if(l->nscan - nregex > ADB_MAX_SCAN || nregex > ADB_MAX_REGEX) {
		snprintf(why, whylen, "it has %u pattern and %u regex rules, "
			"more than the %u and %u that are checked on every "
			"query", (unsigned)(l->nscan - nregex),
			(unsigned)nregex, (unsigned)ADB_MAX_SCAN,
			(unsigned)ADB_MAX_REGEX);
		return 0;
	}
	if(!ab_regex_cost(l, &sc, why, whylen))
		goto done;
	/* canaries: names no real blocklist blocks, of several shapes,
	 * made with the list (a downloaded list's patterns that match one
	 * were dropped already). A fully trusted list (trust: full, or a
	 * zonefile-only list) is taken as it is: the checks above protect
	 * the resolver, these would judge the rules */
	for(i = 0; l->untrusted && i < ADB_NCANARY; i++) {
		if(ab_canary(l, l->canary[i], 0, ntypes, 7, &sc, why, whylen))
			goto done;
	}
	for(i = 0; l->untrusted && fixed[i]; i++)
		if(ab_canary(l, fixed[i], 0, ntypes, 7, &sc, why, whylen))
			goto done;
	for(i = 0; l->untrusted && ips[i]; i++)
		if(ab_canary(l, ips[i], 1, itypes, 3, &sc, why, whylen))
			goto done;
	ok = 1;
done:
	adb_regex_scratch_delete(sc);
	return ok;
}

/* ------------------------------------------------------------- engine */

struct adblock*
adblock_create(void)
{
	struct adblock* ab = calloc(1, sizeof(*ab));
	if(!ab)
		return NULL;
	lock_rw_init(&ab->lock);
	lock_protect(&ab->lock, &ab->lists, sizeof(ab->lists));
	lock_protect(&ab->lock, &ab->num, sizeof(ab->num));
	ab->ttl = 10;
	return ab;
}

/** free the protected names */
static void
ab_protect_free(struct adblock* ab)
{
	size_t i;
	for(i = 0; i < ab->nprotect; i++)
		free(ab->protect[i].name);
	free(ab->protect);
	ab->protect = NULL;
	ab->nprotect = 0;
}

void
adblock_delete(struct adblock* ab)
{
	size_t i;
	if(!ab)
		return;
	lock_rw_destroy(&ab->lock);
	for(i = 0; i < ab->num; i++)
		adb_list_delete(ab->lists[i]);
	free(ab->lists);
	ab_protect_free(ab);
	free(ab);
}

/** add a protected name (any case, trailing dot); the root is not */
static int
ab_protect_add(struct adb_protect** arr, size_t* n, const char* name,
	size_t len)
{
	struct adb_protect* a;
	char* s;
	while(len > 0 && name[len-1] == '.')
		len--;
	if(len == 0)
		return 1;
	if(!(s = malloc(len + 1)))
		return 0;
	ab_lower(s, name, len);
	a = realloc(*arr, (*n + 1) * sizeof(**arr));
	if(!a) {
		free(s);
		return 0;
	}
	*arr = a;
	a[*n].name = s;
	a[*n].len = len;
	(*n)++;
	return 1;
}

/** protect the TLS names of forward-addr / stub-addr lines (ip#name) */
static int
ab_protect_addrs(struct adb_protect** arr, size_t* n,
	struct config_strlist* p)
{
	for(; p; p = p->next) {
		char* hash = strchr(p->str, '#');
		if(hash && !ab_protect_add(arr, n, hash + 1, strlen(hash + 1)))
			return 0;
	}
	return 1;
}

/** protect the host of a url */
static int
ab_protect_url(struct adb_protect** arr, size_t* n, const char* url)
{
	const char* h = strstr(url, "://"), *e;
	h = h ? h + 3 : url;
	if(*h == '[') {
		h++;
		e = strchr(h, ']');
	} else {
		e = h;
		while(*e && *e != '/' && *e != ':')
			e++;
	}
	if(!e)
		return 1;
	return ab_protect_add(arr, n, h, (size_t)(e - h));
}

int
adblock_apply_cfg(struct adblock* ab, struct config_file* cfg)
{
	struct adb_protect* arr = NULL;
	size_t n = 0;
	struct config_stub* s;
	struct config_str2list* lz;
	struct config_strlist* sl;
	struct config_auth* a;
	int ok = 1;
	for(s = cfg->forwards; s && ok; s = s->next) {
		ok = ab_protect_add(&arr, &n, s->name, strlen(s->name)) &&
			ab_protect_addrs(&arr, &n, s->addrs);
		for(sl = s->hosts; sl && ok; sl = sl->next)
			ok = ab_protect_add(&arr, &n, sl->str,
				strlen(sl->str));
	}
	for(s = cfg->stubs; s && ok; s = s->next) {
		ok = ab_protect_add(&arr, &n, s->name, strlen(s->name)) &&
			ab_protect_addrs(&arr, &n, s->addrs);
		for(sl = s->hosts; sl && ok; sl = sl->next)
			ok = ab_protect_add(&arr, &n, sl->str,
				strlen(sl->str));
	}
	for(lz = cfg->local_zones; lz && ok; lz = lz->next)
		ok = ab_protect_add(&arr, &n, lz->str, strlen(lz->str));
	for(sl = cfg->domain_insecure; sl && ok; sl = sl->next)
		ok = ab_protect_add(&arr, &n, sl->str, strlen(sl->str));
	for(sl = cfg->private_domain; sl && ok; sl = sl->next)
		ok = ab_protect_add(&arr, &n, sl->str, strlen(sl->str));
	for(a = cfg->auths; a && ok; a = a->next) {
		if(!a->isadblock && a->name)
			ok = ab_protect_add(&arr, &n, a->name,
				strlen(a->name));
		for(sl = a->urls; sl && ok; sl = sl->next)
			ok = ab_protect_url(&arr, &n, sl->str);
	}
	if(!ok) {
		size_t i;
		for(i = 0; i < n; i++)
			free(arr[i].name);
		free(arr);
		log_err("out of memory");
		return 0;
	}
	lock_rw_wrlock(&ab->lock);
	ab_protect_free(ab);
	ab->protect = arr;
	ab->nprotect = n;
	ab->log = cfg->adblock_log;
	ab->ttl = cfg->adblock_ttl;
	ab->ede = cfg->ede;
	lock_rw_unlock(&ab->lock);
	return 1;
}

int
adblock_set_list(struct adblock* ab, struct adb_list* l, const char* name)
{
	struct adb_list* old = NULL;
	size_t i;
	lock_rw_wrlock(&ab->lock);
	for(i = 0; i < ab->num; i++) {
		if(strcmp(ab->lists[i]->name, name) == 0) {
			old = ab->lists[i];
			if(l) {
				ab->lists[i] = l;
			} else {
				ab->lists[i] = ab->lists[ab->num-1];
				ab->num--;
			}
			break;
		}
	}
	if(!old && l) {
		struct adb_list** a = realloc(ab->lists,
			(ab->num + 1) * sizeof(*a));
		if(!a) {
			lock_rw_unlock(&ab->lock);
			adb_list_delete(l);
			log_err("out of memory");
			return 0;
		}
		ab->lists = a;
		ab->lists[ab->num++] = l;
	}
	lock_rw_unlock(&ab->lock);
	adb_list_delete(old);
	return 1;
}

void
adblock_log_stats(const char* name, const char* src,
	struct adblock_stats* s)
{
	log_info("adblock list %s from %s: %u lines, %u hosts entries, "
		"%u rules (%u by domain, %u patterns, %u regex; %u "
		"exceptions, %u $badfilter); not used: %u for a modifier, "
		"%u unsupported, %u regex not compilable, %u invalid, %u too "
		"long, %u cosmetic; from a download: %u patterns and regex "
		"too broad (or trust: domains), %u over the number checked, "
		"%u restricted to clients or types, %u on a whole top-level "
		"domain or public suffix, %u hosts addresses made 0.0.0.0 / ::",
		name, src, (unsigned)s->lines,
		(unsigned)s->hosts, (unsigned)s->rules, (unsigned)s->domain,
		(unsigned)s->patterns, (unsigned)s->regex,
		(unsigned)s->exceptions, (unsigned)s->badfilter,
		(unsigned)s->skip_modifier, (unsigned)s->skip_unsupported,
		(unsigned)s->skip_regex, (unsigned)s->skip_invalid,
		(unsigned)s->skip_long, (unsigned)s->cosmetic,
		(unsigned)s->skip_pattern, (unsigned)s->skip_cap,
		(unsigned)s->skip_untrusted,
		(unsigned)s->skip_tld, (unsigned)s->hosts_rewritten);
}

int
adblock_active(struct adblock* ab)
{
	int on;
	if(!ab)
		return 0;
	lock_rw_rdlock(&ab->lock);
	on = (ab->num > 0);
	lock_rw_unlock(&ab->lock);
	return on;
}

int
adblock_use_ede(struct adblock* ab)
{
	int on;
	if(!ab)
		return 0;
	lock_rw_rdlock(&ab->lock);
	on = ab->ede;
	lock_rw_unlock(&ab->lock);
	return on;
}

void
adblock_log_block(struct adblock* ab, struct adblock_match* m,
	struct query_info* qinfo, struct sockaddr_storage* client,
	socklen_t clientlen)
{
	char qn[LDNS_MAX_DOMAINLEN];
	char tp[16];
	char ip[128];
	int on;
	if(!ab)
		return;
	lock_rw_rdlock(&ab->lock);
	on = ab->log;
	lock_rw_unlock(&ab->lock);
	if(!on)
		return;
	dname_str(qinfo->qname, qn);
	sldns_wire2str_type_buf(qinfo->qtype, tp, sizeof(tp));
	if(client && clientlen)
		addr_to_str(client, clientlen, ip, sizeof(ip));
	else	snprintf(ip, sizeof(ip), "-");
	log_info("adblock: blocked %s %s from %s by list %s, rule %s%s%s",
		qn, tp, ip, m->list, m->rule,
		strcmp(m->what, "") == 0 ? "" : ", matched ", m->what);
}

/* ------------------------------------------------------ blocked reply */

/** make an rrset in the region */
static struct ub_packed_rrset_key*
ab_rrset(struct regional* region, uint8_t* dname, size_t dlen, uint16_t type,
	time_t ttl, uint8_t datas[][24], size_t* lens, size_t count)
{
	struct ub_packed_rrset_key* k = regional_alloc_zero(region,
		sizeof(*k));
	struct packed_rrset_data* d;
	size_t i;
	if(!k)
		return NULL;
	d = regional_alloc_zero(region, sizeof(*d) + count *
		(sizeof(size_t) + sizeof(uint8_t*) + sizeof(time_t)));
	if(!d)
		return NULL;
	d->rr_len = (size_t*)(d + 1);
	d->rr_data = (uint8_t**)(d->rr_len + count);
	d->rr_ttl = (time_t*)(d->rr_data + count);
	d->ttl = ttl;
	d->count = count;
	d->trust = rrset_trust_auth_noAA;
	d->security = sec_status_insecure;
	for(i = 0; i < count; i++) {
		d->rr_len[i] = lens[i] + 2;
		d->rr_data[i] = regional_alloc(region, lens[i] + 2);
		if(!d->rr_data[i])
			return NULL;
		sldns_write_uint16(d->rr_data[i], (uint16_t)lens[i]);
		memcpy(d->rr_data[i] + 2, datas[i], lens[i]);
		d->rr_ttl[i] = ttl;
	}
	k->entry.data = d;
	k->rk.dname = regional_alloc_init(region, dname, dlen);
	if(!k->rk.dname)
		return NULL;
	k->rk.dname_len = dlen;
	k->rk.type = htons(type);
	k->rk.rrset_class = htons(LDNS_RR_CLASS_IN);
	return k;
}

struct reply_info*
adblock_blocked_reply(struct adblock* ab, struct query_info* qinfo,
	struct adblock_match* m, struct regional* region, time_t timenow)
{
	uint8_t datas[ADBLOCK_MAX_HOSTS_IP][24];
	size_t lens[ADBLOCK_MAX_HOSTS_IP];
	size_t count = 0, an = 0, ns = 0;
	int ttlv = 10;
	time_t ttl;
	struct ub_packed_rrset_key* k = NULL;
	struct reply_info* rep;
	int i;
	if(ab) {
		lock_rw_rdlock(&ab->lock);
		ttlv = ab->ttl;
		lock_rw_unlock(&ab->lock);
	}
	ttl = timenow + (ttlv > 0 ? ttlv : 0);
	if(qinfo->qtype == LDNS_RR_TYPE_A) {
		for(i = 0; i < m->nv4; i++) {
			memcpy(datas[count], m->v4[i], 4);
			lens[count++] = 4;
		}
		if(count == 0) {
			memset(datas[0], 0, 4);
			lens[count++] = 4;
		}
		an = 1;
	} else if(qinfo->qtype == LDNS_RR_TYPE_AAAA) {
		for(i = 0; i < m->nv6; i++) {
			memcpy(datas[count], m->v6[i], 16);
			lens[count++] = 16;
		}
		if(count == 0) {
			memset(datas[0], 0, 16);
			lens[count++] = 16;
		}
		an = 1;
	} else if(qinfo->qtype != LDNS_RR_TYPE_HTTPS) {
		/* NODATA with an SOA, for negative caching:
		 * localhost. nobody.invalid. 100500 1800 900 604800 ttl */
		static const uint8_t names[] = {9,'l','o','c','a','l','h','o',
			's','t',0, 6,'n','o','b','o','d','y',7,'i','n','v','a',
			'l','i','d',0};
		uint8_t* p;
		/* 24 bytes is short for an SOA: use its own buffer */
		uint8_t soa[sizeof(names) + 20];
		memcpy(soa, names, sizeof(names));
		p = soa + sizeof(names);
		sldns_write_uint32(p, 100500);
		sldns_write_uint32(p + 4, 1800);
		sldns_write_uint32(p + 8, 900);
		sldns_write_uint32(p + 12, 604800);
		sldns_write_uint32(p + 16, (uint32_t)(ttlv > 0 ? ttlv : 0));
		k = regional_alloc_zero(region, sizeof(*k));
		if(k) {
			struct packed_rrset_data* d = regional_alloc_zero(
				region, sizeof(*d) + sizeof(size_t) +
				sizeof(uint8_t*) + sizeof(time_t));
			if(!d)
				return NULL;
			d->rr_len = (size_t*)(d + 1);
			d->rr_data = (uint8_t**)(d->rr_len + 1);
			d->rr_ttl = (time_t*)(d->rr_data + 1);
			d->ttl = ttl;
			d->count = 1;
			d->trust = rrset_trust_auth_noAA;
			d->security = sec_status_insecure;
			d->rr_len[0] = sizeof(soa) + 2;
			d->rr_data[0] = regional_alloc(region, sizeof(soa)+2);
			if(!d->rr_data[0])
				return NULL;
			sldns_write_uint16(d->rr_data[0], sizeof(soa));
			memcpy(d->rr_data[0] + 2, soa, sizeof(soa));
			d->rr_ttl[0] = ttl;
			k->entry.data = d;
			k->rk.dname = regional_alloc_init(region, qinfo->qname,
				qinfo->qname_len);
			if(!k->rk.dname)
				return NULL;
			k->rk.dname_len = qinfo->qname_len;
			k->rk.type = htons(LDNS_RR_TYPE_SOA);
			k->rk.rrset_class = htons(LDNS_RR_CLASS_IN);
		} else return NULL;
		ns = 1;
	}
	if(an) {
		k = ab_rrset(region, qinfo->qname, qinfo->qname_len,
			qinfo->qtype, ttl, datas, lens, count);
		if(!k)
			return NULL;
	}
	rep = construct_reply_info_base(region,
		(uint16_t)(BIT_QR | BIT_RA | LDNS_RCODE_NOERROR), 1, ttl, ttl,
		ttl, 0, an, ns, 0, an + ns, sec_status_insecure,
		LDNS_EDE_NONE);
	if(!rep)
		return NULL;
	if(k)
		rep->rrsets[0] = k;
	return rep;
}
