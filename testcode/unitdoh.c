/*
 * testcode/unitdoh.c - unit test for DNS-over-HTTPS upstream routines.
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
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 *
 */

/**
 * \file
 * Calls DNS-over-HTTPS upstream (forward-https-upstream) unit tests.
 * Exits with code 1 on a failure.
 */

#include "config.h"
#include "testcode/unitmain.h"
#include "util/log.h"
#include "util/net_help.h"
#include "util/config_file.h"
#include "util/data/msgreply.h"
#include "sldns/sbuffer.h"
#include "sldns/rrdef.h"
#include "sldns/str2wire.h"
#include "services/outside_network.h"
#include "iterator/iter_fwd.h"
#include "iterator/iter_delegpt.h"
#include "util/netevent.h"
#include "util/ub_event.h"
#include "util/rtt.h"
#include "iterator/iterator.h"
#include <limits.h>
#ifdef HAVE_UNISTD_H
#include <unistd.h>
#endif
#ifndef USE_WINSOCK
#include <sys/socket.h>
#include <sys/ioctl.h>
#endif
#ifdef USE_DOH_UPSTREAM_H2
#include <nghttp2/nghttp2.h>
/* nghttp2 without the nghttp2_ssize API (added in 1.60): the ssize_t
 * API, as in services/outside_network.c, plus the server calls of the
 * in-memory test server */
#if !defined(HAVE_DECL_NGHTTP2_SESSION_MEM_RECV2) || \
	!HAVE_DECL_NGHTTP2_SESSION_MEM_RECV2
typedef ssize_t nghttp2_ssize;
#define nghttp2_data_provider2 nghttp2_data_provider
#define nghttp2_session_mem_recv2 nghttp2_session_mem_recv
#define nghttp2_session_mem_send2 nghttp2_session_mem_send
#define nghttp2_submit_request2 nghttp2_submit_request
#define nghttp2_submit_response2 nghttp2_submit_response
#define nghttp2_submit_data2 nghttp2_submit_data
#endif
#endif

/** DNS-over-HTTPS upstream: port defaults for authextstrtoaddr */
static void doh_port_test(void)
{
	struct sockaddr_storage a;
	socklen_t alen;
	char* auth;
	char s1[] = "192.0.2.1#dns.example";
	char s2[] = "192.0.2.1#dns.example";
	char s3[] = "192.0.2.1@8443#dns.example";
	char s4[] = "192.0.2.1";
	unit_show_func("util/net_help.c", "authextstrtoaddr default_tls_port");
	unit_assert(authextstrtoaddr(s1, &a, &alen, &auth,
		UNBOUND_DNS_OVER_HTTPS_PORT));
	unit_assert(ntohs(((struct sockaddr_in*)&a)->sin_port) == 443);
	unit_assert(auth && strcmp(auth, "dns.example") == 0);
	unit_assert(authextstrtoaddr(s2, &a, &alen, &auth,
		UNBOUND_DNS_OVER_TLS_PORT));
	unit_assert(ntohs(((struct sockaddr_in*)&a)->sin_port) == 853);
	unit_assert(authextstrtoaddr(s3, &a, &alen, &auth,
		UNBOUND_DNS_OVER_HTTPS_PORT));
	unit_assert(ntohs(((struct sockaddr_in*)&a)->sin_port) == 8443);
	unit_assert(authextstrtoaddr(s4, &a, &alen, &auth,
		UNBOUND_DNS_OVER_HTTPS_PORT));
	unit_assert(ntohs(((struct sockaddr_in*)&a)->sin_port) == 53);
	unit_assert(auth == NULL);
}

/** DNS-over-HTTPS upstream: the HTTP/1.1 POST request builder */
static void doh_request_test(void)
{
	sldns_buffer* buf = sldns_buffer_new(1024);
	sldns_buffer* tiny = sldns_buffer_new(64);
	uint8_t msg[30];
	char* req;
	size_t hlen;
	unit_show_func("services/outside_network.c", "doh_build_request");
	unit_assert(buf && tiny);
	memset(msg, 0xab, sizeof(msg));
	msg[0] = 0; msg[1] = 0; /* ID 0, RFC 8484 section 4.1 */
	unit_assert(doh_build_request(buf, "dns.example", 443, "/dns-query",
		msg, sizeof(msg), NULL));
	req = (char*)sldns_buffer_begin(buf);
	unit_assert(strncmp(req, "POST /dns-query HTTP/1.1\r\n", 26) == 0);
	unit_assert(sldns_buffer_limit(buf) > sizeof(msg));
	hlen = sldns_buffer_limit(buf) - sizeof(msg);
	unit_assert(memcmp(req+hlen, msg, sizeof(msg)) == 0);
	unit_assert(hlen >= 4 && memcmp(req+hlen-4, "\r\n\r\n", 4) == 0);
	req[hlen] = 0; /* the body starts with a 0 byte anyway */
	unit_assert(strstr(req, "\r\nHost: dns.example\r\n") != NULL);
	unit_assert(strstr(req, "\r\nContent-Length: 30\r\n") != NULL);
	unit_assert(strstr(req,
		"\r\nContent-Type: application/dns-message\r\n") != NULL);
	unit_assert(strstr(req, "\r\nAccept: application/dns-message\r\n")
		!= NULL);
	unit_assert(strstr(req, "\r\nConnection: close\r\n") != NULL);
	/* no User-Agent without a config */
	unit_assert(strstr(req, "User-Agent") == NULL);
	/* RFC 9112 section 3.2: a port other than 443 is in Host */
	unit_assert(doh_build_request(buf, "dns.example", 8443, "/q", msg,
		sizeof(msg), NULL));
	req = (char*)sldns_buffer_begin(buf);
	req[sldns_buffer_limit(buf) - sizeof(msg)] = 0;
	unit_assert(strstr(req, "\r\nHost: dns.example:8443\r\n") != NULL);
	/* an IPv6 literal is bracketed, the port follows the bracket */
	unit_assert(doh_build_request(buf, "2001:db8::1", 8443, "/q", msg,
		sizeof(msg), NULL));
	req = (char*)sldns_buffer_begin(buf);
	req[sldns_buffer_limit(buf) - sizeof(msg)] = 0;
	unit_assert(strstr(req, "\r\nHost: [2001:db8::1]:8443\r\n") != NULL);
	unit_assert(doh_build_request(buf, "2001:db8::1", 443, "/q", msg,
		sizeof(msg), NULL));
	req = (char*)sldns_buffer_begin(buf);
	req[sldns_buffer_limit(buf) - sizeof(msg)] = 0;
	unit_assert(strstr(req, "\r\nHost: [2001:db8::1]\r\n") != NULL);
	/* refuse values that would break the request */
	unit_assert(!doh_build_request(buf, "dns example", 443, "/dns-query",
		msg, sizeof(msg), NULL));
	unit_assert(!doh_build_request(buf, "dns.example", 443, "dns-query",
		msg, sizeof(msg), NULL));
	unit_assert(!doh_build_request(buf, "dns.example", 443, "/a\r\nX: y",
		msg, sizeof(msg), NULL));
	/* does not fit */
	unit_assert(!doh_build_request(tiny, "dns.example", 443, "/dns-query",
		msg, sizeof(msg), NULL));
	/* the User-Agent */
	unit_assert(doh_build_request(buf, "dns.example", 443, "/q", msg,
		sizeof(msg), "test-ua/1.0"));
	req = (char*)sldns_buffer_begin(buf);
	req[sldns_buffer_limit(buf) - sizeof(msg)] = 0;
	unit_assert(strstr(req, "\r\nUser-Agent: test-ua/1.0\r\n") != NULL);
	sldns_buffer_free(buf);
	sldns_buffer_free(tiny);
}

/** DNS-over-HTTPS upstream: the outside network keeps its own copy of
 * the User-Agent, so set_option, which frees the config string in
 * another thread, does not change what a query reads */
static void doh_user_agent_test(void)
{
	struct outside_network outnet;
	struct config_file* cfg = config_create();
	unit_show_func("services/outside_network.c",
		"outnet_doh_set_user_agent");
	unit_assert(cfg);
	memset(&outnet, 0, sizeof(outnet));
	/* the default is the package name and version */
	unit_assert(outnet_doh_set_user_agent(&outnet, cfg));
	unit_assert(outnet.doh_user_agent && strcmp(outnet.doh_user_agent,
		PACKAGE_NAME "/" PACKAGE_VERSION) == 0);
	unit_assert(config_set_option(cfg, "http-user-agent:", "a/1"));
	unit_assert(outnet_doh_set_user_agent(&outnet, cfg));
	unit_assert(strcmp(outnet.doh_user_agent, "a/1") == 0);
	/* a later set_option does not touch the copy; a fast_reload
	 * picks it up */
	unit_assert(config_set_option(cfg, "http-user-agent:", "b/2"));
	unit_assert(strcmp(outnet.doh_user_agent, "a/1") == 0);
	unit_assert(outnet_doh_set_user_agent(&outnet, cfg));
	unit_assert(strcmp(outnet.doh_user_agent, "b/2") == 0);
	/* hidden: none */
	unit_assert(config_set_option(cfg, "hide-http-user-agent:", "yes"));
	unit_assert(outnet_doh_set_user_agent(&outnet, cfg));
	unit_assert(outnet.doh_user_agent == NULL);
	config_delete(cfg);
}

/** DNS-over-HTTPS upstream: the query timeout from the rtt and
 * tcp-auth-query-timeout, also at 0 and at values where twice the
 * timeout does not fit in an int */
static void doh_timeout_test(void)
{
	unit_show_func("services/outside_network.c", "doh_query_timeout");
	/* known server: the rtt; unknown server: tcp-auth-query-timeout */
	unit_assert(doh_query_timeout(100, 3000) == 100);
	unit_assert(doh_query_timeout(UNKNOWN_SERVER_NICENESS, 3000) == 3000);
	/* capped at twice tcp-auth-query-timeout */
	unit_assert(doh_query_timeout(10000, 3000) == 6000);
	/* 0: no cap, the rtt, as on the DNS-over-TLS path */
	unit_assert(doh_query_timeout(UNKNOWN_SERVER_NICENESS, 0) ==
		UNKNOWN_SERVER_NICENESS);
	unit_assert(doh_query_timeout(RTT_MAX_TIMEOUT, 0) == RTT_MAX_TIMEOUT);
	/* twice these overflows an int; at most the largest rtt, which
	 * keeps the deadline in msec within an int */
	unit_assert(doh_query_timeout(UNKNOWN_SERVER_NICENESS, 1073741824)
		== RTT_MAX_TIMEOUT);
	unit_assert(doh_query_timeout(100, 1073741824) == 100);
	unit_assert(doh_query_timeout(UNKNOWN_SERVER_NICENESS, INT_MAX)
		== RTT_MAX_TIMEOUT);
	/* never below the smallest rtt */
	unit_assert(doh_query_timeout(UNKNOWN_SERVER_NICENESS, 1) ==
		RTT_MIN_TIMEOUT);
}

/** DNS-over-HTTPS upstream: Age subtraction, RFC 8484 section 5.1 */
static void doh_age_test(void)
{
	/* header: 1 question, 2 answers, 0 authority, 1 additional (OPT) */
	uint8_t pkt[] = {
		0x00, 0x00, 0x81, 0x80, 0x00, 0x01, 0x00, 0x02,
		0x00, 0x00, 0x00, 0x01,
		/* question: www.example. A IN */
		3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 0,
		0x00, 0x01, 0x00, 0x01,
		/* answer 1: compressed name, A, TTL 300 */
		0xc0, 0x0c, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x01, 0x2c,
		0x00, 0x04, 192, 0, 2, 1,
		/* answer 2: compressed name, A, TTL 50 */
		0xc0, 0x0c, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x32,
		0x00, 0x04, 192, 0, 2, 2,
		/* OPT: the TTL field holds the DO bit, must not change */
		0x00, 0x00, 0x29, 0x04, 0xd0, 0x00, 0x00, 0x80, 0x00,
		0x00, 0x00
	};
	/* offsets of the TTL fields: RR start + name + type + class */
	size_t a1 = 12+13+4+6, a2 = a1+16, opt = (a2-6)+16+1+4;
	unit_show_func("services/outside_network.c", "doh_subtract_age");
	unit_assert(doh_subtract_age(pkt, sizeof(pkt), 100));
	unit_assert(sldns_read_uint32(pkt+a1) == 200);
	unit_assert(sldns_read_uint32(pkt+a2) == 0); /* floored at 0 */
	unit_assert(sldns_read_uint32(pkt+opt) == 0x00008000);
	/* malformed: truncated rdata */
	unit_assert(!doh_subtract_age(pkt, sizeof(pkt)-3, 1));
	unit_assert(!doh_subtract_age(pkt, 11, 1));
}

/** DNS-over-HTTPS upstream: serviced_cmp transport discriminator */
static void doh_servicedcmp_test(void)
{
	struct serviced_query q1, q2;
	uint8_t qbuf[] = { 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 0,
		0x00, 0x01, 0x00, 0x01 };
	socklen_t alen = (socklen_t)sizeof(q1.addr);
	char n1[] = "a.example", n2[] = "b.example", p1[] = "/dns-query";
	unit_show_func("services/outside_network.c", "serviced_cmp");
	memset(&q1, 0, sizeof(q1));
	q1.qbuf = qbuf;
	q1.qbuflen = sizeof(qbuf);
	unit_assert(ipstrtoaddr("192.0.2.1", 443, &q1.addr, &alen));
	q1.addrlen = alen;
	q2 = q1;
	unit_assert(serviced_cmp(&q1, &q2) == 0);
	/* same ip:port, DoT against DoH */
	q1.ssl_upstream = 1; q1.tls_auth_name = n1;
	q2.ssl_upstream = 1; q2.tls_auth_name = n1; q2.https_path = p1;
	unit_assert(serviced_cmp(&q1, &q2) != 0);
	unit_assert(serviced_cmp(&q1, &q2) == -serviced_cmp(&q2, &q1));
	/* same transport, other auth name */
	q1.https_path = p1;
	unit_assert(serviced_cmp(&q1, &q2) == 0);
	q2.tls_auth_name = n2;
	unit_assert(serviced_cmp(&q1, &q2) != 0);
	/* tcp against udp */
	memset(&q2, 0, sizeof(q2));
	q2.qbuf = qbuf; q2.qbuflen = sizeof(qbuf);
	q2.addr = q1.addr; q2.addrlen = q1.addrlen;
	q1.ssl_upstream = 0; q1.https_path = NULL; q1.tcp_upstream = 1;
	unit_assert(serviced_cmp(&q1, &q2) != 0);
	/* plain DNS ignores the auth name */
	q1.tcp_upstream = 0; q1.tls_auth_name = n1; q2.tls_auth_name = n2;
	unit_assert(serviced_cmp(&q1, &q2) == 0);
}

/** make a forward-zone config stub for the DoH config tests */
static struct config_stub* doh_stub(const char* addr, int https, int tls)
{
	struct config_stub* s = calloc(1, sizeof(*s));
	if(!s) fatal_exit("out of memory");
	s->name = strdup(".");
	if(!s->name || !cfg_strlist_insert(&s->addrs, strdup(addr)))
		fatal_exit("out of memory");
	s->https_upstream = https;
	s->ssl_upstream = tls;
	return s;
}

/** apply one forward zone, return the result of forwards_apply_cfg */
static int doh_apply(struct config_stub* s, const char* bundle,
	int* port, char** path)
{
	struct config_file* cfg = config_create();
	struct iter_forwards* fwd = forwards_create();
	uint8_t root[1] = {0};
	int r;
	if(!cfg || !fwd) fatal_exit("out of memory");
	cfg->forwards = s;
	if(bundle) {
		cfg->tls_cert_bundle = strdup(bundle);
		if(!cfg->tls_cert_bundle) fatal_exit("out of memory");
	}
	r = forwards_apply_cfg(fwd, cfg);
	if(r && port && path) {
		struct delegpt* dp = forwards_lookup(fwd, root,
			LDNS_RR_CLASS_IN, 1);
		unit_assert(dp && dp->target_list);
		unit_assert(dp->https_upstream && dp->ssl_upstream);
		*port = (int)ntohs(((struct sockaddr_in*)
			&dp->target_list->addr)->sin_port);
		*path = strdup(dp->https_path);
	}
	forwards_delete(fwd);
	config_delete(cfg);
	return r;
}

/** DNS-over-HTTPS upstream: read_forwards validation */
static void doh_config_test(void)
{
	int port = 0;
	char* path = NULL;
	struct config_stub* s;
	unit_show_func("iterator/iter_fwd.c", "read_forwards https");
	verbosity = 0;
#if !defined(HAVE_SSL_SET1_DNSNAME) && !defined(HAVE_SSL_SET1_HOST) && !defined(HAVE_X509_VERIFY_PARAM_SET1_HOST)
	/* without a host name check in the SSL library (or without SSL),
	 * https zones are refused; without HTTP/2 they are accepted, for
	 * HTTP/1.1 */
	(void)port; (void)path; (void)s;
	unit_assert(!doh_apply(doh_stub("192.0.2.1#dns.example", 1, 0),
		"/etc/ssl/cert.pem", NULL, NULL));
#else
	unit_assert(doh_apply(doh_stub("192.0.2.1#dns.example", 1, 0),
		"/etc/ssl/cert.pem", &port, &path));
	unit_assert(port == 443);
	unit_assert(path && strcmp(path, "/dns-query") == 0);
	free(path);
	path = NULL;
	s = doh_stub("192.0.2.1#dns.example", 1, 0);
	s->https_path = strdup("/resolve");
	unit_assert(doh_apply(s, "/etc/ssl/cert.pem", &port, &path));
	unit_assert(path && strcmp(path, "/resolve") == 0);
	free(path);
	/* rejected: no #authname, https with tls, no cert store,
	 * a path with a space */
	unit_assert(!doh_apply(doh_stub("192.0.2.1", 1, 0),
		"/etc/ssl/cert.pem", NULL, NULL));
	unit_assert(!doh_apply(doh_stub("192.0.2.1#dns.example", 1, 1),
		"/etc/ssl/cert.pem", NULL, NULL));
	unit_assert(!doh_apply(doh_stub("192.0.2.1#dns.example", 1, 0),
		NULL, NULL, NULL));
	s = doh_stub("192.0.2.1#dns.example", 1, 0);
	s->https_path = strdup("/a b");
	unit_assert(!doh_apply(s, "/etc/ssl/cert.pem", NULL, NULL));
	/* the #authname is checked at load time: it is the TLS name and
	 * the HTTP authority. Empty, odd bytes, an empty label, a label
	 * over 63 or a name over 253 bytes are refused. */
	unit_assert(!doh_apply(doh_stub("192.0.2.1#", 1, 0),
		"/etc/ssl/cert.pem", NULL, NULL));
	unit_assert(!doh_apply(doh_stub("192.0.2.1#dns\001example", 1, 0),
		"/etc/ssl/cert.pem", NULL, NULL));
	unit_assert(!doh_apply(doh_stub("192.0.2.1#dns/example", 1, 0),
		"/etc/ssl/cert.pem", NULL, NULL));
	unit_assert(!doh_apply(doh_stub("192.0.2.1#dns..example", 1, 0),
		"/etc/ssl/cert.pem", NULL, NULL));
	unit_assert(!doh_apply(doh_stub("192.0.2.1#.", 1, 0),
		"/etc/ssl/cert.pem", NULL, NULL));
	{
		char nm[400];
		size_t i;
		memcpy(nm, "192.0.2.1#", 10);
		/* a label of 64 */
		for(i = 10; i < 10+64; i++)
			nm[i] = 'a';
		memcpy(nm+i, ".example", 9);
		unit_assert(!doh_apply(doh_stub(nm, 1, 0),
			"/etc/ssl/cert.pem", NULL, NULL));
		/* 254 bytes in labels of 50 */
		for(i = 10; i < 10+254; i++)
			nm[i] = ((i-10)%51 == 50)?'.':'a';
		nm[i] = 0;
		unit_assert(!doh_apply(doh_stub(nm, 1, 0),
			"/etc/ssl/cert.pem", NULL, NULL));
		/* 253 is fine */
		nm[10+253] = 0;
		unit_assert(doh_apply(doh_stub(nm, 1, 0),
			"/etc/ssl/cert.pem", NULL, NULL));
	}
	/* accepted: a trailing dot, an IPv4 and an IPv6 literal */
	unit_assert(doh_apply(doh_stub("192.0.2.1#dns.example.", 1, 0),
		"/etc/ssl/cert.pem", NULL, NULL));
	unit_assert(doh_apply(doh_stub("192.0.2.1#192.0.2.1", 1, 0),
		"/etc/ssl/cert.pem", NULL, NULL));
	unit_assert(doh_apply(doh_stub("2001:db8::1#2001:db8::1", 1, 0),
		"/etc/ssl/cert.pem", NULL, NULL));
	unit_assert(!doh_apply(doh_stub("2001:db8::1#2001:db8::zz", 1, 0),
		"/etc/ssl/cert.pem", NULL, NULL));
#endif /* host name verification */
}

/** DNS-over-HTTPS upstream: http-user-agent goes in a request header;
 * control bytes such as CR and LF are refused at config load and by
 * set_option */
static void doh_ua_config_test(void)
{
	struct config_file* cfg;
	char fname[64];
	FILE* out;
	unit_show_func("util/config_file.c", "http-user-agent check");
	cfg = config_create();
	unit_assert(cfg);
	unit_assert(config_set_option(cfg, "http-user-agent:", "ok/1.0"));
	unit_assert(strcmp(cfg->http_user_agent, "ok/1.0") == 0);
	/* a tab, and bytes above 0x7f (obs-text), are fine */
	unit_assert(config_set_option(cfg, "http-user-agent:",
		"a\tb \xc3\xa9"));
	unit_assert(config_set_option(cfg, "http-user-agent:", "ok/1.0"));
	/* refused values keep the old one */
	unit_assert(!config_set_option(cfg, "http-user-agent:",
		"ua\r\nX-Injected: 1"));
	unit_assert(!config_set_option(cfg, "http-user-agent:", "ua\001"));
	unit_assert(!config_set_option(cfg, "http-user-agent:", "ua\177"));
	/* RFC 9110 section 5.5: no space or tab at the start or end, an
	 * HTTP/2 field value with one is malformed (RFC 9113 8.2.1) */
	unit_assert(!config_set_option(cfg, "http-user-agent:", " ua"));
	unit_assert(!config_set_option(cfg, "http-user-agent:", "ua "));
	unit_assert(!config_set_option(cfg, "http-user-agent:", "\tua"));
	unit_assert(!config_set_option(cfg, "http-user-agent:", "ua\t"));
	unit_assert(!config_set_option(cfg, "http-user-agent:", " "));
	unit_assert(cfg->http_user_agent &&
		strcmp(cfg->http_user_agent, "ok/1.0") == 0);
	config_delete(cfg);

	/* the config file reader: a backslash keeps a CR in the string */
	snprintf(fname, sizeof(fname), "/tmp/unbound.unittest.doh.%u",
		(unsigned)getpid());
	out = fopen(fname, "w");
	unit_assert(out);
	fprintf(out, "server:\n\thttp-user-agent: \"ua\\\rX-Injected: 1\"\n");
	fclose(out);
	cfg = config_create();
	unit_assert(cfg);
	unit_assert(!config_read(cfg, fname, NULL));
	config_delete(cfg);
	out = fopen(fname, "w");
	unit_assert(out);
	fprintf(out, "server:\n\thttp-user-agent: \"ua/1.0\"\n");
	fclose(out);
	cfg = config_create();
	unit_assert(cfg);
	unit_assert(config_read(cfg, fname, NULL));
	unit_assert(strcmp(cfg->http_user_agent, "ua/1.0") == 0);
	config_delete(cfg);
	unlink(fname);
}

/** DNS-over-HTTPS upstream: Age subtraction over all sections, with
 * a compression pointer after a label, and a NS rdata that holds a name */
static void doh_age_sections_test(void)
{
	/* header: 1 question, 1 answer, 1 authority, 0 additional */
	uint8_t pkt[] = {
		0x00, 0x00, 0x81, 0x80, 0x00, 0x01, 0x00, 0x01,
		0x00, 0x01, 0x00, 0x00,
		/* question: example. A IN, at offset 12 */
		7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 0, 0x00, 0x01,
		0x00, 0x01,
		/* answer: www + pointer to example., A, TTL 3600 */
		3, 'w', 'w', 'w', 0xc0, 0x0c, 0x00, 0x01, 0x00, 0x01,
		0x00, 0x00, 0x0e, 0x10, 0x00, 0x04, 192, 0, 2, 1,
		/* authority: pointer, NS, TTL 86400, rdata ns + pointer */
		0xc0, 0x0c, 0x00, 0x02, 0x00, 0x01, 0x00, 0x01, 0x51,
		0x80, 0x00, 0x05, 2, 'n', 's', 0xc0, 0x0c
	};
	size_t an = 12+13+6+4, ns = an+4+2+4+6;
	unit_show_func("services/outside_network.c", "doh_subtract_age "
		"sections");
	unit_assert(sldns_read_uint32(pkt+an) == 3600);
	unit_assert(sldns_read_uint32(pkt+ns) == 86400);
	unit_assert(doh_subtract_age(pkt, sizeof(pkt), 600));
	unit_assert(sldns_read_uint32(pkt+an) == 3000);
	unit_assert(sldns_read_uint32(pkt+ns) == 85800);
	/* an Age larger than every TTL floors them all at 0 */
	unit_assert(doh_subtract_age(pkt, sizeof(pkt), 0xffffffff));
	unit_assert(sldns_read_uint32(pkt+an) == 0);
	unit_assert(sldns_read_uint32(pkt+ns) == 0);
	/* the counts promise one more RR than there is */
	pkt[11] = 1;
	unit_assert(!doh_subtract_age(pkt, sizeof(pkt), 1));
	pkt[11] = 0;
	/* an unknown label type (0x40) is malformed */
	pkt[12+13] = 0x43;
	unit_assert(!doh_subtract_age(pkt, sizeof(pkt), 1));
}

/** DNS-over-HTTPS upstream: question section check of the response,
 * which replaces the DNS ID match (the ID is 0, RFC 8484 section 4.1) */
static void doh_question_test(void)
{
	struct serviced_query sq;
	/* the query without the ID: flags, counts, www.example. A IN */
	uint8_t qbuf[] = { 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p', 'l',
		'e', 0, 0x00, 0x01, 0x00, 0x01 };
	uint8_t ok[] = { 0x00, 0x00, 0x81, 0x80, 0x00, 0x01, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 3, 'w', 'w', 'w', 7, 'e', 'x', 'a',
		'm', 'p', 'l', 'e', 0, 0x00, 0x01, 0x00, 0x01 };
	uint8_t pkt[sizeof(ok)];
	/* the question at offset 12, the qtype at 25, the qclass at 27 */
	unit_show_func("services/outside_network.c", "doh_question_match");
	memset(&sq, 0, sizeof(sq));
	sq.qbuf = qbuf;
	sq.qbuflen = sizeof(qbuf);
	unit_assert(doh_question_match(&sq, ok, sizeof(ok)));
	/* the qname compare is case insensitive (0x20 is checked later) */
	memcpy(pkt, ok, sizeof(ok));
	pkt[13] = 'W'; pkt[17] = 'E';
	unit_assert(doh_question_match(&sq, pkt, sizeof(pkt)));
	/* another qname of the same length */
	memcpy(pkt, ok, sizeof(ok));
	pkt[14] = 'x';
	unit_assert(!doh_question_match(&sq, pkt, sizeof(pkt)));
	/* another qtype, another qclass */
	memcpy(pkt, ok, sizeof(ok));
	pkt[26] = 28;
	unit_assert(!doh_question_match(&sq, pkt, sizeof(pkt)));
	memcpy(pkt, ok, sizeof(ok));
	pkt[28] = 3;
	unit_assert(!doh_question_match(&sq, pkt, sizeof(pkt)));
	/* qdcount 0 and 2 */
	memcpy(pkt, ok, sizeof(ok));
	pkt[5] = 0;
	unit_assert(!doh_question_match(&sq, pkt, sizeof(pkt)));
	pkt[5] = 2;
	unit_assert(!doh_question_match(&sq, pkt, sizeof(pkt)));
	/* a compression pointer in the question name */
	memcpy(pkt, ok, sizeof(ok));
	pkt[16] = 0xc0;
	unit_assert(!doh_question_match(&sq, pkt, sizeof(pkt)));
	/* truncated in the qname, in the qtype, and shorter than a header */
	unit_assert(!doh_question_match(&sq, ok, 18));
	unit_assert(!doh_question_match(&sq, ok, sizeof(ok)-1));
	unit_assert(!doh_question_match(&sq, ok, 11));
	/* a parent name of the query name: www. against www.example. */
	memcpy(pkt, ok, sizeof(ok));
	pkt[16] = 0; pkt[17] = 0; pkt[18] = 1; pkt[19] = 0; pkt[20] = 1;
	unit_assert(!doh_question_match(&sq, pkt, 21));
}

/** reset the http state of a comm point for the DoH header test */
static void doh_header_reset(struct comm_point* c)
{
	sldns_buffer_clear(c->buffer);
	sldns_buffer_flip(c->buffer);
	c->http_doh = 1;
	c->http_doh_status_ok = 0;
	c->http_doh_in_1xx = 0;
	c->http_doh_ctype_ok = 0;
	c->http_doh_ctype_seen = 0;
	c->http_doh_cl_seen = 0;
	c->http_doh_cl = 0;
	c->http_doh_age = -1;
	c->http_in_headers = 1;
	c->http_in_chunk_headers = 0;
	c->http_is_chunked = 0;
	c->tcp_byte_count = 0;
}

/** feed one header line to the DoH header parser */
static int doh_header(struct comm_point* c, const char* line)
{
	char buf[256];
	(void)strlcpy(buf, line, sizeof(buf));
	return http_process_initial_header_doh(c, buf);
}

/** DNS-over-HTTPS upstream: strict HTTP/1.1 response header parser */
static void doh_header_test(void)
{
	struct comm_point c;
	unit_show_func("util/netevent.c", "http_process_initial_header_doh");
	memset(&c, 0, sizeof(c));
	c.buffer = sldns_buffer_new(256);
	unit_assert(c.buffer);

	/* the status line: only HTTP/1.1 2xx */
	doh_header_reset(&c);
	unit_assert(doh_header(&c, "HTTP/1.1 200 OK"));
	unit_assert(c.http_doh_status_ok);
	doh_header_reset(&c);
	unit_assert(doh_header(&c, "HTTP/1.1 204"));
	doh_header_reset(&c);
	unit_assert(!doh_header(&c, "HTTP/1.0 200 OK"));
	doh_header_reset(&c);
	unit_assert(!doh_header(&c, "HTTP/1.1 505 HTTP Version Not Supported"));
	doh_header_reset(&c);
	unit_assert(!doh_header(&c, "HTTP/1.1 400 Bad Request"));
	doh_header_reset(&c);
	unit_assert(!doh_header(&c, "HTTP/1.1 301 Moved Permanently"));
	doh_header_reset(&c);
	unit_assert(!doh_header(&c, "HTTP/1.1 2x0 OK"));
	doh_header_reset(&c);
	unit_assert(!doh_header(&c, "HTTP/1.1 2000 OK"));
	doh_header_reset(&c);
	unit_assert(!doh_header(&c, "HTTP/2 200"));
	doh_header_reset(&c);
	unit_assert(!doh_header(&c, ""));

	/* interim 1xx responses are skipped, RFC 9110 section 15.2; their
	 * headers are not recorded; 101 is refused */
	doh_header_reset(&c);
	unit_assert(doh_header(&c, "HTTP/1.1 100 Continue"));
	unit_assert(!c.http_doh_status_ok && c.http_doh_in_1xx);
	unit_assert(doh_header(&c, ""));
	unit_assert(!c.http_doh_in_1xx && c.http_in_headers);
	unit_assert(doh_header(&c, "HTTP/1.1 103 Early Hints"));
	unit_assert(doh_header(&c, "Content-Length: 9999"));
	unit_assert(doh_header(&c, "Content-Type: text/html"));
	unit_assert(doh_header(&c, ""));
	unit_assert(!c.http_doh_cl_seen && !c.http_doh_ctype_seen);
	unit_assert(c.tcp_byte_count == 0);
	unit_assert(doh_header(&c, "HTTP/1.1 200 OK"));
	unit_assert(c.http_doh_status_ok);
	unit_assert(doh_header(&c, "Content-Length: 29"));
	unit_assert(doh_header(&c, "Content-Type: application/dns-message"));
	unit_assert(c.http_doh_ctype_ok && c.tcp_byte_count == 29);
	doh_header_reset(&c);
	unit_assert(!doh_header(&c, "HTTP/1.1 101 Switching Protocols"));
	doh_header_reset(&c);
	unit_assert(!doh_header(&c, "HTTP/1.1 1x0 Continue"));

	/* Content-Length: case insensitive, optional whitespace */
	doh_header_reset(&c);
	unit_assert(doh_header(&c, "HTTP/1.1 200 OK"));
	unit_assert(doh_header(&c, "content-length:42"));
	unit_assert(c.tcp_byte_count == 42);
	doh_header_reset(&c);
	unit_assert(doh_header(&c, "HTTP/1.1 200 OK"));
	unit_assert(doh_header(&c, "Content-Length: \t 65535 "));
	unit_assert(c.tcp_byte_count == 65535);
	doh_header_reset(&c);
	unit_assert(doh_header(&c, "HTTP/1.1 200 OK"));
	unit_assert(!doh_header(&c, "Content-Length: 65536"));
	unit_assert(!doh_header(&c, "Content-Length: 70000"));
	unit_assert(!doh_header(&c, "Content-Length: -1"));
	unit_assert(!doh_header(&c, "Content-Length: +12"));
	unit_assert(!doh_header(&c, "Content-Length: -0"));
	unit_assert(!doh_header(&c, "Content-Length: 12abc"));
	unit_assert(!doh_header(&c, "Content-Length:"));
	/* RFC 9112 section 6.3 item 5: repeated values must be equal */
	doh_header_reset(&c);
	unit_assert(doh_header(&c, "HTTP/1.1 200 OK"));
	unit_assert(doh_header(&c, "Content-Length: 42"));
	unit_assert(doh_header(&c, "Content-Length: 42"));
	unit_assert(c.tcp_byte_count == 42);
	unit_assert(!doh_header(&c, "Content-Length: 43"));
	doh_header_reset(&c);
	unit_assert(doh_header(&c, "HTTP/1.1 200 OK"));
	unit_assert(doh_header(&c, "Content-Length: 9999"));
	unit_assert(!doh_header(&c, "Content-Length: 42"));
	/* a longer header name with the same prefix is not it */
	c.tcp_byte_count = 5;
	unit_assert(doh_header(&c, "Content-Lengthy: 9"));
	unit_assert(c.tcp_byte_count == 5);

	/* Content-Type, RFC 8484 section 6; parameters are ignored */
	doh_header_reset(&c);
	unit_assert(doh_header(&c, "HTTP/1.1 200 OK"));
	unit_assert(doh_header(&c, "content-type:application/dns-message"));
	unit_assert(c.http_doh_ctype_ok);
	/* a second Content-Type is refused, whatever the value */
	unit_assert(!doh_header(&c, "Content-Type: application/dns-message"));
	doh_header_reset(&c);
	unit_assert(doh_header(&c, "HTTP/1.1 200 OK"));
	unit_assert(doh_header(&c, "Content-Type: text/html"));
	unit_assert(!c.http_doh_ctype_ok);
	unit_assert(!doh_header(&c, "Content-Type: application/dns-message"));
	doh_header_reset(&c);
	unit_assert(doh_header(&c, "HTTP/1.1 200 OK"));
	unit_assert(doh_header(&c,
		"Content-Type: Application/DNS-Message; charset=x"));
	unit_assert(c.http_doh_ctype_ok);
	doh_header_reset(&c);
	unit_assert(doh_header(&c, "HTTP/1.1 200 OK"));
	unit_assert(doh_header(&c, "Content-Type: application/dns-messages"));
	unit_assert(!c.http_doh_ctype_ok);

	/* Age, RFC 8484 section 5.1; invalid values are ignored */
	doh_header_reset(&c);
	unit_assert(doh_header(&c, "HTTP/1.1 200 OK"));
	unit_assert(doh_header(&c, "Age: abc"));
	unit_assert(c.http_doh_age == -1);
	unit_assert(doh_header(&c, "Age: -5"));
	unit_assert(c.http_doh_age == -1);
	unit_assert(doh_header(&c, "Age: +5"));
	unit_assert(c.http_doh_age == -1);
	unit_assert(doh_header(&c, "Age: -0"));
	unit_assert(c.http_doh_age == -1);
	unit_assert(doh_header(&c, "X-Age: 7"));
	unit_assert(c.http_doh_age == -1);
	unit_assert(doh_header(&c, "age:100"));
	unit_assert(c.http_doh_age == 100);

	/* Transfer-Encoding: only chunked; then Content-Length is ignored */
	doh_header_reset(&c);
	unit_assert(doh_header(&c, "HTTP/1.1 200 OK"));
	unit_assert(!doh_header(&c, "Transfer-Encoding: gzip, chunked"));
	unit_assert(!doh_header(&c, "Transfer-Encoding: chunkedx"));
	unit_assert(doh_header(&c, "transfer-encoding:Chunked"));
	unit_assert(c.http_is_chunked && c.tcp_byte_count == 0);
	unit_assert(doh_header(&c, "Content-Length: 99"));
	unit_assert(c.tcp_byte_count == 0);
	unit_assert(doh_header(&c, ""));
	unit_assert(c.http_in_headers == 0 && c.http_in_chunk_headers == 1);

	/* the end of the headers: a close-delimited or an empty body is
	 * an error */
	doh_header_reset(&c);
	unit_assert(doh_header(&c, "HTTP/1.1 200 OK"));
	unit_assert(doh_header(&c, "Content-Type: application/dns-message"));
	unit_assert(!doh_header(&c, ""));
	doh_header_reset(&c);
	unit_assert(doh_header(&c, "HTTP/1.1 200 OK"));
	unit_assert(doh_header(&c, "Content-Length: 0"));
	unit_assert(!doh_header(&c, ""));
	doh_header_reset(&c);
	unit_assert(doh_header(&c, "HTTP/1.1 200 OK"));
	unit_assert(doh_header(&c, "Content-Length: 29"));
	unit_assert(doh_header(&c, ""));
	unit_assert(c.http_in_headers == 0 && c.http_in_chunk_headers == 0);
	unit_assert(c.tcp_byte_count == 29);
	sldns_buffer_free(c.buffer);
}

#ifndef USE_WINSOCK
/** an HTTP/1.1 client comm point that reads from a socket pair, with a
 * small buffer. It closes without a callback on failure (tcp_do_close)
 * and the responses fed to it end before the body, so the callback is
 * never called. */
static struct comm_point*
h1t_new(struct comm_base* base, sldns_buffer* temp, int doh, int* sv)
{
	struct comm_point* c;
	int sz = 65536;
	unit_assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	(void)setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
	(void)setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
	fd_set_nonblock(sv[0]);
	c = comm_point_create_http_out(base, 4096, NULL, NULL, temp);
	unit_assert(c);
	c->fd = sv[0];
	c->tcp_is_reading = 1;
	c->tcp_do_close = 1;
	c->http_doh = doh;
	c->http_doh_age = -1;
	return c;
}

/** write the text to the peer socket of the http comm point and let it
 * read, one read per call, until the socket is empty or it closed */
static void
h1t_feed(struct comm_point* c, int* sv, const char* txt, size_t len)
{
	unit_assert(write(sv[1], txt, len) == (ssize_t)len);
	while(c->fd != -1) {
		int avail = 0;
		unit_assert(ioctl(sv[0], FIONREAD, &avail) == 0);
		if(avail == 0)
			break;
		comm_point_http_handle_callback(c->fd, UB_EV_READ, c);
	}
}

/** close the peer socket and delete the http comm point */
static void
h1t_free(struct comm_point* c, int* sv)
{
	close(sv[1]);
	comm_point_delete(c);
}

/** the start of a HTTP/1.1 response with many headers, more than the
 * 4096 byte buffer of the comm point, that stops before the body */
static size_t
h1t_many(char* buf, size_t len, int nhdr)
{
	size_t n = 0;
	int i;
	n += snprintf(buf+n, len-n, "HTTP/1.1 200 OK\r\n"
		"Content-Type: application/dns-message\r\n");
	for(i=0; i<nhdr; i++)
		n += snprintf(buf+n, len-n, "X-Filler-%d: "
			"abcdefghijklmnopqrstuvwxyz\r\n", i);
	n += snprintf(buf+n, len-n, "Content-Length: 33\r\n\r\n");
	unit_assert(n < len);
	return n;
}

/** HTTP/1.1 client header lines: a read that fills the buffer, and a
 * long line that arrives one byte at a time */
static void
doh_h1_read_test(void)
{
	struct comm_base* base = comm_base_create(0);
	sldns_buffer* temp = sldns_buffer_new(4096);
	struct comm_point* c;
	char* buf = malloc(40000);
	int sv[2], doh;
	size_t n, i;
	unit_show_func("util/netevent.c", "comm_point_http_handle_read");
	unit_assert(base && temp && buf);
	for(doh=0; doh<2; doh++) {
		/* 300 headers, about 11 KB, in one write: the first read
		 * fills the buffer and ends inside a line. For DoH the
		 * earlier lines are moved out and the rest is read; the
		 * auth zone http client keeps its behaviour and fails */
		c = h1t_new(base, temp, doh, sv);
		n = h1t_many(buf, 40000, 300);
		unit_assert(n > 3*4096);
		h1t_feed(c, sv, buf, n);
		if(doh) {
			unit_assert(c->fd != -1);
			unit_assert(c->http_in_headers == 0);
			unit_assert(c->tcp_byte_count == 33);
		} else {
			unit_assert(c->fd == -1);
		}
		h1t_free(c, sv);

		/* a single line longer than the buffer still fails */
		c = h1t_new(base, temp, doh, sv);
		n = (size_t)snprintf(buf, 40000, "HTTP/1.1 200 OK\r\nX-Long: ");
		memset(buf+n, 'a', 5000);
		n += 5000;
		memcpy(buf+n, "\r\n\r\n", 4);
		n += 4;
		h1t_feed(c, sv, buf, n);
		unit_assert(c->fd == -1);
		h1t_free(c, sv);

		/* a long line, one byte per read: the scan resumes where
		 * it stopped, and the line is found when it ends */
		c = h1t_new(base, temp, doh, sv);
		n = (size_t)snprintf(buf, 40000, "HTTP/1.1 200 OK\r\n");
		h1t_feed(c, sv, buf, n);
		unit_assert(c->fd != -1 && c->http_in_headers == 1);
		n = (size_t)snprintf(buf, 40000, "X-Long: ");
		memset(buf+n, 'a', 3000);
		n += 3000;
		n += (size_t)snprintf(buf+n, 40000-n, "\r\nContent-Type: "
			"application/dns-message\r\nContent-Length: 44\r\n\r\n");
		for(i=0; i<n; i++) {
			h1t_feed(c, sv, buf+i, 1);
			unit_assert(c->fd != -1);
			if(i < 8+3000+1) {
				/* all bytes of the line so far have been
				 * scanned once, none of them is the LF */
				unit_assert(c->http_scanned == i+1);
			}
		}
		unit_assert(c->http_in_headers == 0);
		unit_assert(c->tcp_byte_count == 44);
		h1t_free(c, sv);
	}
	free(buf);
	sldns_buffer_free(temp);
	comm_base_delete(base);
}
#endif /* !USE_WINSOCK */

/** the wait list: removal from any place, in O(1) */
static void
doh_wait_list_test(void)
{
	struct outside_network outnet;
	struct doh_query d[3];
	unit_show_func("services/outside_network.c", "doh wait list");
	memset(&outnet, 0, sizeof(outnet));
	memset(d, 0, sizeof(d));
	outnet.num_tcp = 1;
	doh_test_wait_add(&outnet, &d[0]);
	doh_test_wait_add(&outnet, &d[1]);
	doh_test_wait_add(&outnet, &d[2]);
	unit_assert(outnet.doh_wait_first == &d[0] &&
		outnet.doh_wait_last == &d[2]);
	unit_assert(d[1].wait_prev == &d[0] && d[2].wait_prev == &d[1]);
	/* the middle one */
	doh_test_wait_remove(&outnet, &d[1]);
	unit_assert(!d[1].on_wait_list && !d[1].wait_prev && !d[1].wait_next);
	unit_assert(d[0].wait_next == &d[2] && d[2].wait_prev == &d[0]);
	/* not on the list: nothing changes */
	doh_test_wait_remove(&outnet, &d[1]);
	unit_assert(outnet.doh_wait_first == &d[0] &&
		outnet.doh_wait_last == &d[2]);
	/* the last, then the first */
	doh_test_wait_remove(&outnet, &d[2]);
	unit_assert(outnet.doh_wait_last == &d[0] && !d[0].wait_next);
	doh_test_wait_add(&outnet, &d[1]);
	doh_test_wait_remove(&outnet, &d[0]);
	unit_assert(outnet.doh_wait_first == &d[1] &&
		outnet.doh_wait_last == &d[1] && !d[1].wait_prev);
	doh_test_wait_remove(&outnet, &d[1]);
	unit_assert(outnet.doh_wait_first == NULL &&
		outnet.doh_wait_last == NULL);
}

#ifdef USE_DOH_UPSTREAM_H2
/*
 * DNS-over-HTTPS upstream over HTTP/2: the client protocol layer of
 * services/outside_network.c, against an in-memory nghttp2 server.
 */

/** a test query: serviced query, doh query and the DNS message */
struct h2t_q {
	/** serviced query */
	struct serviced_query sq;
	/** doh query */
	struct doh_query doh;
	/** the DNS query, ID 0 */
	uint8_t msg[300];
};

/** response body for the test server */
struct h2t_src {
	/** data */
	const uint8_t* p;
	/** length and offset */
	size_t len, off;
	/** send trailers after the body */
	int trailer;
};

/** test server */
struct h2t_srv {
	/** server session */
	nghttp2_session* s;
	/** complete requests, by stream id / 2 */
	int req[16];
	/** request bodies */
	uint8_t body[16][300];
	/** request body lengths */
	size_t bodylen[16];
	/** number of complete requests */
	int nreq;
	/** request headers of stream 1, "name: value\n" */
	char hdrs[1024];
	/** RST_STREAM frames received, last stream and code */
	int nrst;
	/** PING frames received, not counting ACKs */
	int nping;
	/** last RST_STREAM stream and error code */
	int32_t rst_id;
	/** error code */
	uint32_t rst_code;
	/** response bodies, by stream id / 2 */
	struct h2t_src src[16];
};

static int
h2t_srv_on_header(nghttp2_session* ATTR_UNUSED(s), const nghttp2_frame* f,
	const uint8_t* name, size_t namelen, const uint8_t* value,
	size_t valuelen, uint8_t ATTR_UNUSED(flags), void* arg)
{
	struct h2t_srv* srv = (struct h2t_srv*)arg;
	if(f->hd.stream_id == 1 && strlen(srv->hdrs) + namelen + valuelen
		+ 4 < sizeof(srv->hdrs))
		snprintf(srv->hdrs + strlen(srv->hdrs), sizeof(srv->hdrs) -
			strlen(srv->hdrs), "%.*s: %.*s\n", (int)namelen,
			(const char*)name, (int)valuelen, (const char*)value);
	return 0;
}

static int
h2t_srv_on_data(nghttp2_session* ATTR_UNUSED(s), uint8_t ATTR_UNUSED(flags),
	int32_t id, const uint8_t* data, size_t len, void* arg)
{
	struct h2t_srv* srv = (struct h2t_srv*)arg;
	int i = id/2;
	if(i < 16 && srv->bodylen[i] + len <= sizeof(srv->body[i])) {
		memcpy(srv->body[i] + srv->bodylen[i], data, len);
		srv->bodylen[i] += len;
	}
	return 0;
}

static int
h2t_srv_on_frame(nghttp2_session* ATTR_UNUSED(s), const nghttp2_frame* f,
	void* arg)
{
	struct h2t_srv* srv = (struct h2t_srv*)arg;
	if((f->hd.type == NGHTTP2_HEADERS || f->hd.type == NGHTTP2_DATA) &&
		(f->hd.flags & NGHTTP2_FLAG_END_STREAM)) {
		if(f->hd.stream_id/2 < 16)
			srv->req[f->hd.stream_id/2] = 1;
		srv->nreq++;
	}
	if(f->hd.type == NGHTTP2_PING && !(f->hd.flags & NGHTTP2_FLAG_ACK))
		srv->nping++;
	if(f->hd.type == NGHTTP2_RST_STREAM) {
		srv->nrst++;
		srv->rst_id = f->hd.stream_id;
		srv->rst_code = f->rst_stream.error_code;
	}
	return 0;
}

static nghttp2_ssize
h2t_srv_read(nghttp2_session* s, int32_t id, uint8_t* buf, size_t length,
	uint32_t* flags, nghttp2_data_source* source, void* ATTR_UNUSED(arg))
{
	struct h2t_src* b = (struct h2t_src*)source->ptr;
	size_t n = b->len - b->off;
	if(n > length)
		n = length;
	memcpy(buf, b->p + b->off, n);
	b->off += n;
	if(b->off == b->len) {
		*flags |= NGHTTP2_DATA_FLAG_EOF;
		if(b->trailer) {
			/* a content-type in the trailers must be ignored */
			nghttp2_nv t[1] = {{(uint8_t*)"content-type",
				(uint8_t*)"text/html", 12, 9,
				NGHTTP2_NV_FLAG_NONE}};
			*flags |= NGHTTP2_DATA_FLAG_NO_END_STREAM;
			unit_assert(nghttp2_submit_trailer(s, id, t, 1) == 0);
		}
	}
	return (nghttp2_ssize)n;
}

/** start a test server */
static void
h2t_srv_new(struct h2t_srv* srv)
{
	nghttp2_session_callbacks* cbs;
	nghttp2_option* opt;
	memset(srv, 0, sizeof(*srv));
	unit_assert(nghttp2_session_callbacks_new(&cbs) == 0);
	unit_assert(nghttp2_option_new(&opt) == 0);
	/* a hostile server may send a larger header block than the
	 * nghttp2 default of 64 KiB */
	nghttp2_option_set_max_send_header_block_length(opt, 262144);
	nghttp2_session_callbacks_set_on_header_callback(cbs,
		h2t_srv_on_header);
	nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cbs,
		h2t_srv_on_data);
	nghttp2_session_callbacks_set_on_frame_recv_callback(cbs,
		h2t_srv_on_frame);
	unit_assert(nghttp2_session_server_new2(&srv->s, cbs, srv, opt) == 0);
	nghttp2_session_callbacks_del(cbs);
	nghttp2_option_del(opt);
	unit_assert(nghttp2_submit_settings(srv->s, NGHTTP2_FLAG_NONE, NULL,
		0) == 0);
}

/** respond on a stream; ctype NULL for none, clen NULL for none */
static void
h2t_respond(struct h2t_srv* srv, int32_t id, const char* status,
	const char* ctype, const char* clen, const char* age,
	const uint8_t* body, size_t len, int trailer)
{
	nghttp2_nv nv[4];
	size_t n = 0;
	nghttp2_data_provider2 prd;
	struct h2t_src* b = &srv->src[id/2];
#define H2T_NV(a, v) do { nv[n].name = (uint8_t*)(a); \
	nv[n].namelen = strlen(a); nv[n].value = (uint8_t*)(v); \
	nv[n].valuelen = strlen(v); nv[n].flags = NGHTTP2_NV_FLAG_NONE; \
	n++; } while(0)
	H2T_NV(":status", status);
	if(ctype) H2T_NV("content-type", ctype);
	if(clen) H2T_NV("content-length", clen);
	if(age) H2T_NV("age", age);
#undef H2T_NV
	b->p = body;
	b->len = len;
	b->off = 0;
	b->trailer = trailer;
	prd.source.ptr = b;
	prd.read_callback = h2t_srv_read;
	unit_assert(nghttp2_submit_response2(srv->s, id, nv, n, &prd) == 0);
}

/** move bytes both ways until nothing moves */
static void
h2t_exchange(struct doh_h2_conn* hc, struct h2t_srv* srv)
{
	int moved;
	do {
		const uint8_t* d;
		long n;
		nghttp2_ssize m;
		moved = 0;
		while(hc->state != doh_h2_dead &&
			(n = doh_h2_test_send(hc, &d)) > 0) {
			unit_assert(nghttp2_session_mem_recv2(srv->s, d,
				(size_t)n) == (nghttp2_ssize)n);
			moved = 1;
		}
		while((m = nghttp2_session_mem_send2(srv->s, &d)) > 0) {
			if(hc->state != doh_h2_dead)
				(void)doh_h2_test_recv(hc, d, (size_t)m);
			moved = 1;
		}
		unit_assert(m == 0);
	} while(moved);
}

/** make a test query for qname */
static void
h2t_q_init(struct h2t_q* q, struct outside_network* outnet,
	const char* qname, char* authname)
{
	size_t dlen = sizeof(q->msg) - 16;
	memset(q, 0, sizeof(*q));
	q->msg[5] = 1; /* qdcount */
	unit_assert(sldns_str2wire_dname_buf(qname, q->msg+12, &dlen) == 0);
	q->msg[12+dlen+1] = LDNS_RR_TYPE_A;
	q->msg[12+dlen+3] = LDNS_RR_CLASS_IN;
	q->sq.outnet = outnet;
	q->sq.tls_auth_name = authname;
	q->sq.https_path = "/dns-query";
	q->sq.qbuf = q->msg + 2; /* without the ID */
	q->sq.qbuflen = 12 + dlen + 4 - 2;
	unit_assert(ipstrtoaddr("192.0.2.1", 443, &q->sq.addr,
		&q->sq.addrlen));
	q->doh.outnet = outnet;
	q->doh.sq = &q->sq;
	q->doh.msg = q->msg;
	q->doh.msglen = 12 + dlen + 4;
	q->doh.age = -1;
}

/** the answer the test server gives: the query with QR set */
static size_t
h2t_answer(struct h2t_q* q, uint8_t* buf)
{
	memcpy(buf, q->msg, q->doh.msglen);
	buf[2] |= 0x80;
	return q->doh.msglen;
}

/** take a query off the done list; check how it finished */
static void
h2t_done(struct outside_network* outnet, struct h2t_q* q, int error,
	int requeue)
{
	struct doh_query* d = &q->doh;
	unit_assert(d->on_done_list);
	unit_assert(d->done_error == error);
	unit_assert(d->done_requeue == requeue);
	unit_assert(d->h2 == NULL && d->stream_id == 0);
	if(d->done_prev) d->done_prev->done_next = d->done_next;
	else outnet->doh_done_first = d->done_next;
	if(d->done_next) d->done_next->done_prev = d->done_prev;
	else outnet->doh_done_last = d->done_prev;
	d->on_done_list = 0;
	d->done_prev = d->done_next = NULL;
}

/** check that the response of q is the answer to q */
static void
h2t_check_answer(struct h2t_q* q)
{
	uint8_t want[300];
	size_t len = h2t_answer(q, want);
	unit_assert(sldns_buffer_limit(q->doh.resp) == len);
	unit_assert(memcmp(sldns_buffer_begin(q->doh.resp), want, len) == 0);
	unit_assert(doh_question_match(&q->sq,
		sldns_buffer_begin(q->doh.resp), len));
}

static void
h2t_q_free(struct h2t_q* q)
{
	sldns_buffer_free(q->doh.resp);
	q->doh.resp = NULL;
}

/** basic: queued before the handshake, multiplexed, answered out of
 * order and matched by stream; 1xx, trailers and Age */
static void
doh_h2_basic_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q1, q2, q3;
	struct doh_h2_conn* hc;
	uint8_t a1[300], a2[300], a3[300];
	size_t l1, l2, l3;
	nghttp2_nv info[1] = {{(uint8_t*)":status", (uint8_t*)"103", 7, 3,
		NGHTTP2_NV_FLAG_NONE}};
	char clen[40];
	unit_show_func("services/outside_network.c", "doh_h2 streams");
	h2t_q_init(&q1, outnet, "one.example.", "dns.example");
	h2t_q_init(&q2, outnet, "two.example.", "dns.example");
	h2t_q_init(&q3, outnet, "three.example.", "dns.example");
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_attach(hc, &q1.doh));
	unit_assert(doh_h2_test_attach(hc, &q2.doh));
	unit_assert(doh_h2_test_attach(hc, &q3.doh));
	unit_assert(hc->num_queries == 3 && q1.doh.stream_id == 0);
	unit_assert(q1.doh.h2_cold && q3.doh.h2_cold);
	unit_assert(doh_h2_test_open(hc));
	unit_assert(hc->state == doh_h2_open && hc->mem > 0);
	unit_assert(q1.doh.stream_id == 1 && q2.doh.stream_id == 3 &&
		q3.doh.stream_id == 5);
	h2t_srv_new(&srv);
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 3);
	unit_assert(q1.doh.h2_sent && q2.doh.h2_sent && q3.doh.h2_sent);
	/* the request: RFC 8484 POST with content-length (issue #1469) */
	snprintf(clen, sizeof(clen), "content-length: %u\n",
		(unsigned)q1.doh.msglen);
	unit_assert(strstr(srv.hdrs, ":method: POST\n"));
	unit_assert(strstr(srv.hdrs, ":scheme: https\n"));
	unit_assert(strstr(srv.hdrs, ":authority: dns.example\n"));
	unit_assert(strstr(srv.hdrs, ":path: /dns-query\n"));
	unit_assert(strstr(srv.hdrs, "content-type: application/dns-message\n"));
	unit_assert(strstr(srv.hdrs, "accept: application/dns-message\n"));
	unit_assert(strstr(srv.hdrs, clen));
	unit_assert(srv.bodylen[0] == q1.doh.msglen &&
		memcmp(srv.body[0], q1.msg, q1.doh.msglen) == 0);
	/* answers in reverse order; stream 3 has an interim 103 whose
	 * content-type must not count; stream 1 has trailers */
	l1 = h2t_answer(&q1, a1);
	l2 = h2t_answer(&q2, a2);
	l3 = h2t_answer(&q3, a3);
	h2t_respond(&srv, 5, "200", "application/dns-message", NULL, "100",
		a3, l3, 0);
	unit_assert(nghttp2_submit_headers(srv.s, NGHTTP2_FLAG_NONE, 3, NULL,
		info, 1, NULL) == 0);
	h2t_respond(&srv, 3, "200", "application/dns-message; x=y", NULL,
		NULL, a2, l2, 0);
	h2t_respond(&srv, 1, "200", "application/dns-message", NULL, NULL,
		a1, l1, 1);
	h2t_exchange(hc, &srv);
	h2t_done(outnet, &q3, NETEVENT_NOERROR, 0);
	h2t_done(outnet, &q2, NETEVENT_NOERROR, 0);
	h2t_done(outnet, &q1, NETEVENT_NOERROR, 0);
	unit_assert(outnet->doh_done_first == NULL);
	h2t_check_answer(&q1);
	h2t_check_answer(&q2);
	h2t_check_answer(&q3);
	unit_assert(q3.doh.age == 100 && q1.doh.age == -1);
	unit_assert(q1.doh.ctype_ok && !q1.doh.h2_bad);
	unit_assert(q2.doh.ctype_ok && !q2.doh.h2_bad);
	unit_assert(q2.doh.http_status == 200);
	/* empty, open and pooled: the idle timer runs */
	unit_assert(hc->num_queries == 0 && hc->state == doh_h2_open &&
		hc->in_tree);
	unit_assert(comm_timer_is_set(hc->idle_timer));
	h2t_q_free(&q1); h2t_q_free(&q2); h2t_q_free(&q3);

	/* per-stream failures on the same connection; it stays open */
	{
		struct h2t_q q4, q5, q6, q7, q8;
		static uint8_t big[70000];
		uint8_t a[300];
		size_t l;
		h2t_q_init(&q4, outnet, "four.example.", "dns.example");
		h2t_q_init(&q5, outnet, "five.example.", "dns.example");
		h2t_q_init(&q6, outnet, "six.example.", "dns.example");
		h2t_q_init(&q7, outnet, "seven.example.", "dns.example");
		h2t_q_init(&q8, outnet, "eight.example.", "dns.example");
		/* warm connection: submitted at once */
		unit_assert(doh_h2_test_attach(hc, &q4.doh));
		unit_assert(q4.doh.stream_id == 7 && !q4.doh.h2_cold);
		unit_assert(!comm_timer_is_set(hc->idle_timer));
		unit_assert(doh_h2_test_attach(hc, &q5.doh));
		unit_assert(doh_h2_test_attach(hc, &q6.doh));
		unit_assert(doh_h2_test_attach(hc, &q7.doh));
		unit_assert(doh_h2_test_attach(hc, &q8.doh));
		h2t_exchange(hc, &srv);
		unit_assert(srv.nreq == 8);
		l = h2t_answer(&q4, a);
		/* 404 */
		h2t_respond(&srv, 7, "404", "application/dns-message", NULL,
			NULL, a, l, 0);
		/* content-type text/html: the stream completes, the
		 * response check (doh_check_response) refuses it */
		h2t_respond(&srv, 11, "200", "text/html", NULL, NULL, a, l, 0);
		/* content-length that does not match the body: nghttp2
		 * resets the stream */
		h2t_respond(&srv, 13, "200", "application/dns-message", "100",
			NULL, a, l, 0);
		/* larger than 65535: cancelled once it overflows */
		h2t_respond(&srv, 15, "200", "application/dns-message", NULL,
			NULL, big, sizeof(big), 0);
		h2t_exchange(hc, &srv);
		/* a repeated content-type; nghttp2 passes both on */
		{
			nghttp2_nv nv[3] = {
				{(uint8_t*)":status", (uint8_t*)"200", 7, 3,
				NGHTTP2_NV_FLAG_NONE},
				{(uint8_t*)"content-type", (uint8_t*)
				"application/dns-message", 12, 23,
				NGHTTP2_NV_FLAG_NONE},
				{(uint8_t*)"content-type", (uint8_t*)
				"application/dns-message", 12, 23,
				NGHTTP2_NV_FLAG_NONE}};
			nghttp2_data_provider2 prd;
			struct h2t_src* b = &srv.src[9/2];
			b->p = a; b->len = l; b->off = 0; b->trailer = 0;
			prd.source.ptr = b;
			prd.read_callback = h2t_srv_read;
			unit_assert(nghttp2_submit_response2(srv.s, 9, nv, 3,
				&prd) == 0);
		}
		h2t_exchange(hc, &srv);
		h2t_done(outnet, &q4, NETEVENT_CLOSED, 0);
		h2t_done(outnet, &q6, NETEVENT_NOERROR, 0);
		unit_assert(!q6.doh.ctype_ok);
		h2t_done(outnet, &q7, NETEVENT_CLOSED, 0);
		/* the client resets the stream at the overflow */
		h2t_done(outnet, &q8, NETEVENT_CLOSED, 0);
		unit_assert(q8.doh.resp_overflow);
		h2t_done(outnet, &q5, NETEVENT_CLOSED, 0);
		unit_assert(q5.doh.h2_bad);
		unit_assert(outnet->doh_done_first == NULL);
		unit_assert(hc->state == doh_h2_open && hc->num_queries == 0);
		h2t_q_free(&q4); h2t_q_free(&q5); h2t_q_free(&q6);
		h2t_q_free(&q7); h2t_q_free(&q8);
	}
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
}

/** GOAWAY: streams above last_stream_id are refused and sent again
 * once; the connection drains and closes after its last stream */
static void
doh_h2_goaway_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q1, q2, q3, q4;
	struct doh_h2_conn* hc;
	uint8_t a[300];
	size_t l;
	unit_show_func("services/outside_network.c", "doh_h2 GOAWAY");
	h2t_q_init(&q1, outnet, "one.example.", "dns2.example");
	h2t_q_init(&q2, outnet, "two.example.", "dns2.example");
	h2t_q_init(&q3, outnet, "three.example.", "dns2.example");
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_attach(hc, &q1.doh));
	unit_assert(doh_h2_test_attach(hc, &q2.doh));
	unit_assert(doh_h2_test_attach(hc, &q3.doh));
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 3);
	l = h2t_answer(&q1, a);
	unit_assert(nghttp2_submit_goaway(srv.s, NGHTTP2_FLAG_NONE, 1,
		NGHTTP2_NO_ERROR, NULL, 0) == 0);
	h2t_respond(&srv, 1, "200", "application/dns-message", NULL, NULL,
		a, l, 0);
	h2t_exchange(hc, &srv);
	h2t_done(outnet, &q1, NETEVENT_NOERROR, 0);
	h2t_check_answer(&q1);
	/* not processed by the server: sent again, no RTT penalty */
	h2t_done(outnet, &q2, NETEVENT_NOERROR, 1);
	h2t_done(outnet, &q3, NETEVENT_NOERROR, 1);
	unit_assert(q2.doh.h2_requeued && q3.doh.h2_requeued);
	/* out of the pool, and closed after its last stream */
	unit_assert(!hc->in_tree && hc->state == doh_h2_dead);
	unit_assert(hc->num_queries == 0);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);

	/* a query that was sent again is refused again: it fails */
	h2t_q_init(&q4, outnet, "four.example.", "dns2.example");
	q4.doh.h2_requeued = 1;
	hc = doh_h2_test_conn_new(outnet, &q4.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_attach(hc, &q4.doh));
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	h2t_exchange(hc, &srv);
	unit_assert(nghttp2_submit_rst_stream(srv.s, NGHTTP2_FLAG_NONE, 1,
		NGHTTP2_REFUSED_STREAM) == 0);
	h2t_exchange(hc, &srv);
	h2t_done(outnet, &q4, NETEVENT_CLOSED, 0);
	unit_assert(hc->state == doh_h2_open);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_done_first == NULL);
	h2t_q_free(&q1); h2t_q_free(&q2); h2t_q_free(&q3); h2t_q_free(&q4);
}

/** fast_reload with a new TLS configuration drains the open
 * connections: unsent requests move, sent ones finish, then it closes */
static void
doh_h2_drain_all_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q1, q2, q3;
	struct doh_h2_conn* hc, *idle;
	uint8_t a[300];
	size_t l;
	unit_show_func("services/outside_network.c", "outnet_doh_drain_all");
	h2t_q_init(&q1, outnet, "one.example.", "dns3.example");
	h2t_q_init(&q2, outnet, "two.example.", "dns3.example");
	h2t_q_init(&q3, outnet, "three.example.", "dns4.example");
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_attach(hc, &q1.doh));
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 1 && q1.doh.h2_sent);
	/* submitted, its HEADERS are not sent yet */
	unit_assert(doh_h2_test_attach(hc, &q2.doh));
	unit_assert(!q2.doh.h2_sent);
	/* an open connection without queries */
	idle = doh_h2_test_conn_new(outnet, &q3.sq);
	unit_assert(idle);
	unit_assert(doh_h2_test_open(idle));

	outnet_doh_drain_all(outnet);
	unit_assert(hc->state == doh_h2_draining && !hc->in_tree);
	unit_assert(idle->state == doh_h2_dead && !idle->in_tree);
	/* the unsent request goes to another connection */
	h2t_done(outnet, &q2, NETEVENT_NOERROR, 1);
	/* the sent one finishes here, then the connection closes */
	l = h2t_answer(&q1, a);
	h2t_respond(&srv, 1, "200", "application/dns-message", NULL, NULL,
		a, l, 0);
	h2t_exchange(hc, &srv);
	h2t_done(outnet, &q1, NETEVENT_NOERROR, 0);
	h2t_check_answer(&q1);
	unit_assert(hc->state == doh_h2_dead && hc->num_queries == 0);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	doh_h2_test_conn_free(idle);
	unit_assert(outnet->doh_done_first == NULL);
	h2t_q_free(&q1); h2t_q_free(&q2); h2t_q_free(&q3);
}

/** MAX_CONCURRENT_STREAMS, cancel of a held and a sent stream, stream
 * id exhaustion */
static void
doh_h2_limits_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q1, q2, q3;
	struct doh_h2_conn* hc;
	nghttp2_settings_entry iv[1] = {{
		NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, 1}};
	unit_show_func("services/outside_network.c", "doh_h2 limits");
	h2t_q_init(&q1, outnet, "one.example.", "dns3.example");
	h2t_q_init(&q2, outnet, "two.example.", "dns3.example");
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	unit_assert(nghttp2_submit_settings(srv.s, NGHTTP2_FLAG_NONE, iv, 1)
		== 0);
	h2t_exchange(hc, &srv);
	/* the server allows one stream: nghttp2 holds the second HEADERS */
	unit_assert(doh_h2_test_attach(hc, &q1.doh));
	unit_assert(doh_h2_test_attach(hc, &q2.doh));
	unit_assert(q1.doh.stream_id == 1 && q2.doh.stream_id == 3);
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 1 && q1.doh.h2_sent && !q2.doh.h2_sent);
	/* cancel the held one: it never goes out */
	doh_h2_test_cancel(&q2.doh);
	unit_assert(q2.doh.h2 == NULL && hc->num_queries == 1);
	/* cancel the sent one: RST_STREAM(CANCEL) */
	doh_h2_test_cancel(&q1.doh);
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 1 && srv.nrst == 1 && srv.rst_id == 1 &&
		srv.rst_code == NGHTTP2_CANCEL);
	/* cancelled queries are not delivered, the connection stays */
	unit_assert(outnet->doh_done_first == NULL);
	unit_assert(hc->state == doh_h2_open && hc->num_queries == 0 &&
		comm_timer_is_set(hc->idle_timer));

	/* stream ids used up: the connection drains. The test moves no
	 * bytes in attach, so the request is still unsent when the drain
	 * starts: it goes to another connection, not as a requeue, and
	 * the drained connection closes */
	h2t_q_init(&q3, outnet, "three.example.", "dns3.example");
	unit_assert(nghttp2_session_set_next_stream_id(hc->session,
		0x7fffffff) == 0);
	unit_assert(doh_h2_test_attach(hc, &q3.doh));
	unit_assert(!hc->in_tree && hc->state == doh_h2_dead);
	h2t_done(outnet, &q3, NETEVENT_NOERROR, 1);
	unit_assert(!q3.doh.h2_requeued && srv.nreq == 1);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	h2t_q_free(&q1); h2t_q_free(&q2); h2t_q_free(&q3);
}

/** move the client's bytes to the server, not back */
static void
h2t_to_srv(struct doh_h2_conn* hc, struct h2t_srv* srv)
{
	const uint8_t* d;
	long n;
	while(hc->state != doh_h2_dead &&
		(n = doh_h2_test_send(hc, &d)) > 0)
		unit_assert(nghttp2_session_mem_recv2(srv->s, d, (size_t)n)
			== (nghttp2_ssize)n);
}

/** move the server's bytes to the client, not back */
static void
h2t_from_srv(struct doh_h2_conn* hc, struct h2t_srv* srv)
{
	const uint8_t* d;
	nghttp2_ssize m;
	while((m = nghttp2_session_mem_send2(srv->s, &d)) > 0)
		unit_assert(doh_h2_test_recv(hc, d, (size_t)m));
	unit_assert(m == 0);
}

/** attach a heap copy of the test query, which the deadline callback
 * can free; doh_finish then skips the serviced query callbacks, the
 * test clears doh->sq first */
static struct doh_query*
h2t_heap_attach(struct doh_h2_conn* hc, struct h2t_q* q)
{
	struct doh_query* d = (struct doh_query*)malloc(sizeof(*d));
	unit_assert(d);
	memcpy(d, &q->doh, sizeof(*d));
	unit_assert(doh_h2_test_attach(hc, d));
	return d;
}

/** run the deadline of a heap query that only loses its stream: the
 * server gets RST_STREAM(CANCEL) for it, the connection stays */
static void
h2t_deadline_cancel(struct doh_h2_conn* hc, struct h2t_srv* srv,
	struct doh_query* d)
{
	int32_t id = d->stream_id;
	int nrst = srv->nrst;
	unit_assert(id > 0 && d->h2_sent);
	d->sq = NULL;
	doh_timer_cb(d); /* frees d */
	unit_assert(hc->state == doh_h2_open && hc->in_tree);
	h2t_to_srv(hc, srv);
	unit_assert(srv->nrst == nrst + 1 && srv->rst_id == id &&
		srv->rst_code == NGHTTP2_CANCEL);
	unit_assert(hc->outnet->doh_done_first == NULL);
}

/** stream deadline: the late stream is cancelled. When nothing came back
 * since it was sent, a PING goes out; the connection is closed only when
 * the PING gets no answer in time */
static void
doh_h2_deadline_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q1, q2, q3, q4, q5, q6, q7;
	struct doh_query* d, *d2;
	struct doh_h2_conn* hc;
	/* the answer body; nghttp2 reads it during the exchange */
	uint8_t a[300];
	size_t alen;
	char cl[16];
	unit_show_func("services/outside_network.c", "doh_h2 deadline");
	h2t_q_init(&q1, outnet, "one.example.", "dns4.example");
	h2t_q_init(&q2, outnet, "two.example.", "dns4.example");
	h2t_q_init(&q3, outnet, "three.example.", "dns4.example");
	h2t_q_init(&q4, outnet, "four.example.", "dns4.example");
	h2t_q_init(&q5, outnet, "five.example.", "dns4.example");
	h2t_q_init(&q6, outnet, "six.example.", "dns4.example");
	h2t_q_init(&q7, outnet, "seven.example.", "dns4.example");
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);

	/* cold: the query waited for the handshake. The server's SETTINGS
	 * arrive before the request goes out, nothing after it: the
	 * stream is cancelled and a PING goes out; its answer keeps the
	 * connection */
	d = h2t_heap_attach(hc, &q1);
	unit_assert(d->h2_cold);
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	h2t_from_srv(hc, &srv);
	h2t_to_srv(hc, &srv);
	unit_assert(srv.nreq == 1 && d->h2_sent);
	unit_assert(hc->frames_in == d->frames_at_send);
	h2t_deadline_cancel(hc, &srv, d);
	unit_assert(srv.nping == 1);
	unit_assert(comm_timer_is_set(hc->ping_timer));
	h2t_exchange(hc, &srv);
	/* the PING ACK stopped the timer */
	unit_assert(!comm_timer_is_set(hc->ping_timer));

	/* warm, and a frame (PING) came back after the request: the
	 * connection is alive, no PING from the client */
	d = h2t_heap_attach(hc, &q2);
	unit_assert(!d->h2_cold);
	h2t_to_srv(hc, &srv);
	unit_assert(srv.nreq == 2 && d->h2_sent);
	unit_assert(nghttp2_submit_ping(srv.s, NGHTTP2_FLAG_NONE, NULL) == 0);
	h2t_from_srv(hc, &srv);
	unit_assert(hc->frames_in > d->frames_at_send);
	h2t_deadline_cancel(hc, &srv, d);
	unit_assert(srv.nping == 1);
	unit_assert(!comm_timer_is_set(hc->ping_timer));
	h2t_exchange(hc, &srv);

	/* warm, nothing came back, the query was sent again after
	 * REFUSED_STREAM: the same */
	q3.doh.h2_requeued = 1;
	d = h2t_heap_attach(hc, &q3);
	h2t_to_srv(hc, &srv);
	unit_assert(srv.nreq == 3 && d->h2_sent);
	unit_assert(hc->frames_in == d->frames_at_send);
	h2t_deadline_cancel(hc, &srv, d);
	unit_assert(srv.nping == 2);
	h2t_exchange(hc, &srv);
	unit_assert(!comm_timer_is_set(hc->ping_timer));

	/* warm, nothing came back: a slow answer on a quiet connection.
	 * The PING is answered; the connection and the other stream
	 * stay, and that stream gets its answer */
	d = h2t_heap_attach(hc, &q4);
	unit_assert(doh_h2_test_attach(hc, &q5.doh));
	h2t_to_srv(hc, &srv);
	unit_assert(srv.nreq == 5);
	unit_assert(hc->frames_in == d->frames_at_send);
	h2t_deadline_cancel(hc, &srv, d);
	unit_assert(srv.nping == 3);
	unit_assert(comm_timer_is_set(hc->ping_timer));
	h2t_exchange(hc, &srv);
	unit_assert(!comm_timer_is_set(hc->ping_timer));
	unit_assert(hc->state == doh_h2_open && hc->in_tree);
	alen = h2t_answer(&q5, a);
	snprintf(cl, sizeof(cl), "%d", (int)alen);
	h2t_respond(&srv, q5.doh.stream_id, "200", "application/dns-message",
		cl, NULL, a, alen, 0);
	h2t_exchange(hc, &srv);
	h2t_done(outnet, &q5, NETEVENT_NOERROR, 0);
	h2t_check_answer(&q5);

	/* warm, nothing came back, and the PING gets no answer either: the
	 * connection is silent. It is closed when the PING timer fires and
	 * every query on it fails with a timeout, so the iterator tries
	 * other servers */
	d = h2t_heap_attach(hc, &q4);
	d2 = h2t_heap_attach(hc, &q7);
	unit_assert(doh_h2_test_attach(hc, &q6.doh));
	h2t_to_srv(hc, &srv);
	unit_assert(srv.nreq == 8);
	unit_assert(hc->frames_in == d->frames_at_send);
	h2t_deadline_cancel(hc, &srv, d);
	unit_assert(srv.nping == 4);
	unit_assert(comm_timer_is_set(hc->ping_timer));
	/* one PING at a time: a second late stream sends none */
	h2t_deadline_cancel(hc, &srv, d2);
	unit_assert(srv.nping == 4);
	unit_assert(hc->state == doh_h2_open && hc->num_queries == 1);
	/* nothing moves from the server to the client */
	doh_h2_ping_timer_cb(hc);
	unit_assert(hc->state == doh_h2_dead && !hc->in_tree);
	unit_assert(hc->num_queries == 0);
	h2t_done(outnet, &q6, NETEVENT_TIMEOUT, 0);
	unit_assert(outnet->doh_done_first == NULL);
	/* a closed connection sends nothing more */
	h2t_to_srv(hc, &srv);
	unit_assert(srv.nrst == 6);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	h2t_q_free(&q1); h2t_q_free(&q2); h2t_q_free(&q3);
	h2t_q_free(&q4); h2t_q_free(&q5); h2t_q_free(&q6);
	h2t_q_free(&q7);
}

/** the frame counter does not overflow: frames past INT_MAX still show
 * a live connection at a stream deadline */
static void
doh_h2_frames_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q1;
	struct doh_query* d;
	struct doh_h2_conn* hc;
	uint64_t start = (uint64_t)INT_MAX - 100;
	int i, j;
	unit_show_func("services/outside_network.c", "doh_h2 frame counter");
	h2t_q_init(&q1, outnet, "one.example.", "dns7.example");
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	h2t_exchange(hc, &srv);
	/* as after a long life, or a hostile flood */
	hc->frames_in = start;
	d = h2t_heap_attach(hc, &q1);
	h2t_to_srv(hc, &srv);
	unit_assert(srv.nreq == 1 && d->h2_sent);
	unit_assert(d->frames_at_send == start);
	/* 200 PINGs, in batches, the ACKs go out in between as the pump
	 * writes after each read (nghttp2 limits unanswered ones) */
	for(i=0; i<4; i++) {
		for(j=0; j<50; j++)
			unit_assert(nghttp2_submit_ping(srv.s,
				NGHTTP2_FLAG_NONE, NULL) == 0);
		h2t_from_srv(hc, &srv);
		h2t_to_srv(hc, &srv);
	}
	unit_assert(hc->state == doh_h2_open);
	unit_assert(hc->frames_in == start + 200);
	unit_assert(hc->frames_in > (uint64_t)INT_MAX);
	unit_assert(hc->frames_in > d->frames_at_send);
	/* the deadline sees a live connection: cancel only, no PING */
	h2t_deadline_cancel(hc, &srv, d);
	unit_assert(srv.nping == 0);
	unit_assert(!comm_timer_is_set(hc->ping_timer));
	h2t_exchange(hc, &srv);
	unit_assert(hc->num_queries == 0);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	h2t_q_free(&q1);
}

/** a server that did not pick h2 is h1-only for 600 seconds, per
 * address, port and authentication name */
static void
doh_h1_only_test(struct outside_network* outnet)
{
	struct h2t_q q1, q2, q3;
	struct doh_h2_conn* hc;
	time_t now = *outnet->now_secs;
	unit_show_func("services/outside_network.c", "doh_h1_only");
	h2t_q_init(&q1, outnet, "one.example.", "dns5.example");
	h2t_q_init(&q2, outnet, "two.example.", "dns5.example");
	h2t_q_init(&q3, outnet, "three.example.", "dns6.example");
	unit_assert(ipstrtoaddr("192.0.2.1", 8443, &q2.sq.addr,
		&q2.sq.addrlen));
	unit_assert(!doh_h2_test_h1_only(outnet, &q1.sq));
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	doh_h2_test_h1_only_set(hc);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h1_only->count == 1);
	unit_assert(doh_h2_test_h1_only(outnet, &q1.sq));
	/* another port, another authentication name */
	unit_assert(!doh_h2_test_h1_only(outnet, &q2.sq));
	unit_assert(!doh_h2_test_h1_only(outnet, &q3.sq));
	*outnet->now_secs = now + 599;
	unit_assert(doh_h2_test_h1_only(outnet, &q1.sq));
	/* expired: removed, and h2 is offered again */
	*outnet->now_secs = now + 600;
	unit_assert(!doh_h2_test_h1_only(outnet, &q1.sq));
	unit_assert(outnet->doh_h1_only->count == 0);
	unit_assert(!doh_h2_test_h1_only(outnet, &q1.sq));
	*outnet->now_secs = now;
}

/** a server that sends no SETTINGS after the TLS handshake is closed
 * by the connect timer; one that did is not */
static void
doh_h2_preface_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q1, q2;
	struct doh_h2_conn* hc;
	unit_show_func("services/outside_network.c", "doh_h2 preface");
	h2t_q_init(&q1, outnet, "one.example.", "dns7.example");
	h2t_q_init(&q2, outnet, "two.example.", "dns7.example");
	/* open, the request went out, nothing came back */
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_attach(hc, &q1.doh));
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	h2t_to_srv(hc, &srv);
	unit_assert(srv.nreq == 1 && q1.doh.h2_sent && !hc->settings_in);
	doh_h2_connect_timer_cb(hc);
	unit_assert(hc->state == doh_h2_dead && !hc->in_tree);
	h2t_done(outnet, &q1, NETEVENT_TIMEOUT, 0);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);

	/* the server's SETTINGS arrived: the timer stops and the
	 * connection stays */
	hc = doh_h2_test_conn_new(outnet, &q2.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_attach(hc, &q2.doh));
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	h2t_exchange(hc, &srv);
	unit_assert(hc->settings_in && srv.nreq == 1);
	unit_assert(!comm_timer_is_set(hc->connect_timer));
	doh_h2_connect_timer_cb(hc);
	unit_assert(hc->state == doh_h2_open && hc->num_queries == 1);
	doh_h2_test_cancel(&q2.doh);
	unit_assert(outnet->doh_done_first == NULL);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	h2t_q_free(&q1); h2t_q_free(&q2);
}

/** GOAWAY while requests wait in nghttp2 for a stream slot (server
 * MAX_CONCURRENT_STREAMS 1; doh_dispatch attaches no more than that,
 * but the limit can drop after the attach): they go to another
 * connection at once, without using up their one resend after
 * REFUSED_STREAM (each attach still counts toward DOH_H2_MAX_TRIES,
 * see doh_h2_requeue_cap_test), and nothing of them is sent */
static void
doh_h2_goaway_held_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q1, q2, q3;
	struct doh_h2_conn* hc;
	const uint8_t* d;
	uint8_t a[300];
	size_t l;
	nghttp2_settings_entry iv[1] = {{
		NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, 1}};
	unit_show_func("services/outside_network.c", "doh_h2 GOAWAY held");
	h2t_q_init(&q1, outnet, "one.example.", "dns8.example");
	h2t_q_init(&q2, outnet, "two.example.", "dns8.example");
	h2t_q_init(&q3, outnet, "three.example.", "dns8.example");
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	unit_assert(nghttp2_submit_settings(srv.s, NGHTTP2_FLAG_NONE, iv, 1)
		== 0);
	h2t_exchange(hc, &srv);
	unit_assert(doh_h2_test_attach(hc, &q1.doh));
	unit_assert(doh_h2_test_attach(hc, &q2.doh));
	/* q3 was sent again once already; a move does not use that up */
	q3.doh.h2_requeued = 1;
	unit_assert(doh_h2_test_attach(hc, &q3.doh));
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 1 && q1.doh.h2_sent && !q2.doh.h2_sent &&
		!q3.doh.h2_sent);
	/* GOAWAY, and the held stream 1 is still open */
	unit_assert(nghttp2_submit_goaway(srv.s, NGHTTP2_FLAG_NONE, 1,
		NGHTTP2_NO_ERROR, NULL, 0) == 0);
	h2t_from_srv(hc, &srv);
	unit_assert(hc->state == doh_h2_draining && !hc->in_tree);
	unit_assert(hc->num_queries == 1 && hc->q_first == &q1.doh);
	h2t_done(outnet, &q2, NETEVENT_NOERROR, 1);
	h2t_done(outnet, &q3, NETEVENT_NOERROR, 1);
	unit_assert(!q2.doh.h2_requeued && q3.doh.h2_requeued);
	/* their HEADERS never go out, and no RST_STREAM either */
	unit_assert(doh_h2_test_send(hc, &d) == 0);
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 1 && srv.nrst == 0);
	/* the held stream finishes, then the connection closes */
	l = h2t_answer(&q1, a);
	h2t_respond(&srv, 1, "200", "application/dns-message", NULL, NULL,
		a, l, 0);
	h2t_exchange(hc, &srv);
	h2t_done(outnet, &q1, NETEVENT_NOERROR, 0);
	h2t_check_answer(&q1);
	unit_assert(hc->state == doh_h2_dead);
	unit_assert(outnet->doh_done_first == NULL);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);

	/* as in the pump, a write runs before the drain: GOAWAY and the
	 * end of the held stream arrive together, the write takes the
	 * queued request and nghttp2 refuses it locally. It never left:
	 * sent again, also when it was sent again once already (it is
	 * on its first of DOH_H2_MAX_TRIES connections) */
	h2t_q_free(&q1); h2t_q_free(&q2);
	h2t_q_init(&q1, outnet, "one.example.", "dns8.example");
	h2t_q_init(&q2, outnet, "two.example.", "dns8.example");
	q2.doh.h2_requeued = 1;
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	unit_assert(nghttp2_submit_settings(srv.s, NGHTTP2_FLAG_NONE, iv, 1)
		== 0);
	h2t_exchange(hc, &srv);
	unit_assert(doh_h2_test_attach(hc, &q1.doh));
	unit_assert(doh_h2_test_attach(hc, &q2.doh));
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 1 && q1.doh.h2_sent && !q2.doh.h2_sent);
	l = h2t_answer(&q1, a);
	unit_assert(nghttp2_submit_goaway(srv.s, NGHTTP2_FLAG_NONE, 1,
		NGHTTP2_NO_ERROR, NULL, 0) == 0);
	h2t_respond(&srv, 1, "200", "application/dns-message", NULL, NULL,
		a, l, 0);
	{
		nghttp2_ssize m;
		while((m = nghttp2_session_mem_send2(srv.s, &d)) > 0)
			unit_assert(nghttp2_session_mem_recv2(hc->session, d,
				(size_t)m) == m);
	}
	(void)doh_h2_test_send(hc, &d);
	h2t_done(outnet, &q1, NETEVENT_NOERROR, 0);
	h2t_done(outnet, &q2, NETEVENT_NOERROR, 1);
	unit_assert(!q2.doh.h2_sent && hc->num_queries == 0);
	/* the next I/O drains and closes it */
	unit_assert(doh_h2_test_recv(hc, a, 0));
	unit_assert(hc->state == doh_h2_dead);
	unit_assert(outnet->doh_done_first == NULL);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	h2t_q_free(&q1); h2t_q_free(&q2); h2t_q_free(&q3);
}

/** body source that ends the DATA without END_STREAM */
static nghttp2_ssize
h2t_part_read(nghttp2_session* ATTR_UNUSED(s), int32_t ATTR_UNUSED(id),
	uint8_t* buf, size_t length, uint32_t* flags,
	nghttp2_data_source* source, void* ATTR_UNUSED(arg))
{
	struct h2t_src* b = (struct h2t_src*)source->ptr;
	size_t n = b->len;
	if(n > length)
		n = length;
	memcpy(buf, b->p, n);
	*flags |= NGHTTP2_DATA_FLAG_EOF | NGHTTP2_DATA_FLAG_NO_END_STREAM;
	return (nghttp2_ssize)n;
}

/** a response that is not complete: RST_STREAM(NO_ERROR) before
 * END_STREAM fails; a body larger than 65535 bytes is cancelled at the
 * overflow and another stream on the connection is answered */
static void
doh_h2_body_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q1, q2, q3;
	struct doh_h2_conn* hc;
	static uint8_t big[1000000];
	uint8_t a[300];
	size_t l;
	struct h2t_src part;
	nghttp2_data_provider2 prd;
	nghttp2_nv nv[3] = {{(uint8_t*)":status", (uint8_t*)"200", 7, 3,
		NGHTTP2_NV_FLAG_NONE}, {(uint8_t*)"content-type",
		(uint8_t*)"application/dns-message", 12, 23,
		NGHTTP2_NV_FLAG_NONE}, {(uint8_t*)"content-length",
		(uint8_t*)"500", 14, 3, NGHTTP2_NV_FLAG_NONE}};
	unit_show_func("services/outside_network.c", "doh_h2 body");
	h2t_q_init(&q1, outnet, "a-rather-long-name.example.", "dns9.example");
	h2t_q_init(&q2, outnet, "big.example.", "dns9.example");
	h2t_q_init(&q3, outnet, "small.example.", "dns9.example");
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_attach(hc, &q1.doh));
	unit_assert(doh_h2_test_attach(hc, &q2.doh));
	unit_assert(doh_h2_test_attach(hc, &q3.doh));
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 3);
	/* stream 1: headers and the whole answer, no END_STREAM, then
	 * RST_STREAM(NO_ERROR) */
	l = h2t_answer(&q1, a);
	unit_assert(nghttp2_submit_headers(srv.s, NGHTTP2_FLAG_NONE, 1, NULL,
		nv, 3, NULL) == 0);
	part.p = a; part.len = l; part.off = 0; part.trailer = 0;
	memset(&prd, 0, sizeof(prd));
	prd.source.ptr = &part;
	prd.read_callback = h2t_part_read;
	unit_assert(nghttp2_submit_data2(srv.s, NGHTTP2_FLAG_NONE, 1, &prd)
		== 0);
	h2t_exchange(hc, &srv);
	unit_assert(q1.doh.h2 != NULL && !q1.doh.h2_end);
	unit_assert(nghttp2_submit_rst_stream(srv.s, NGHTTP2_FLAG_NONE, 1,
		NGHTTP2_NO_ERROR) == 0);
	h2t_exchange(hc, &srv);
	h2t_done(outnet, &q1, NETEVENT_CLOSED, 0);
	/* stream 3: 1 MB; the client resets it with CANCEL once it is
	 * more than 65535 bytes, it does not take in the whole body */
	h2t_respond(&srv, 3, "200", "application/dns-message", NULL, NULL,
		big, sizeof(big), 0);
	h2t_exchange(hc, &srv);
	h2t_done(outnet, &q2, NETEVENT_CLOSED, 0);
	unit_assert(q2.doh.resp_overflow);
	unit_assert(srv.nrst == 1 && srv.rst_id == 3 &&
		srv.rst_code == NGHTTP2_CANCEL);
	unit_assert(srv.src[3/2].off < 200000);
	/* stream 5 on the same connection */
	l = h2t_answer(&q3, a);
	h2t_respond(&srv, 5, "200", "application/dns-message", NULL, NULL,
		a, l, 0);
	h2t_exchange(hc, &srv);
	h2t_done(outnet, &q3, NETEVENT_NOERROR, 0);
	unit_assert(q3.doh.h2_end);
	h2t_check_answer(&q3);
	unit_assert(hc->state == doh_h2_open && hc->num_queries == 0);
	unit_assert(outnet->doh_done_first == NULL);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	h2t_q_free(&q1); h2t_q_free(&q2); h2t_q_free(&q3);
}

/** nghttp2 does not clear the user data of a stream (as nghttp2 before
 * 1.33.0 for a request that waits in its queue): nghttp2 still holds the
 * query after the detach, so the connection dies before nghttp2 runs
 * again, and the stream gets no callback with the query */
static void
doh_h2_user_data_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q1, q2;
	struct doh_h2_conn* hc;
	uint8_t a[300];
	size_t len;
	int32_t id;
	unit_show_func("services/outside_network.c", "doh_h2 stream user data");
	h2t_q_init(&q1, outnet, "one.example.", "dns10.example");
	h2t_q_init(&q2, outnet, "two.example.", "dns10.example");
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	h2t_exchange(hc, &srv);
	unit_assert(doh_h2_test_attach(hc, &q1.doh));
	unit_assert(doh_h2_test_attach(hc, &q2.doh));
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 2 && q1.doh.h2_sent && q2.doh.h2_sent);
	id = q1.doh.stream_id;
	/* an id that nghttp2 has no record of: it refuses to set the user
	 * data, and stream 1 keeps &q1.doh */
	q1.doh.stream_id = 101;
	doh_h2_test_cancel(&q1.doh);
	unit_assert(q1.doh.h2 == NULL && q1.doh.stream_id == 0);
	unit_assert(hc->state == doh_h2_dead && !hc->in_tree);
	h2t_done(outnet, &q2, NETEVENT_CLOSED, 0);
	/* the server answers the stream: nothing reaches the client, the
	 * freed query would not be used */
	len = h2t_answer(&q1, a);
	h2t_respond(&srv, id, "200", "application/dns-message", NULL, NULL,
		a, len, 0);
	h2t_exchange(hc, &srv);
	unit_assert(!q1.doh.on_done_list && q1.doh.http_status == 0);
	unit_assert(outnet->doh_done_first == NULL);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	h2t_q_free(&q1); h2t_q_free(&q2);
}

/** the deadline frees a query whose HEADERS still wait in the nghttp2
 * queue (beyond the server's MAX_CONCURRENT_STREAMS 1); when the
 * server answers the first stream, the slot frees and nghttp2 must not
 * use the freed query for the queued request (h2recv-1 with nghttp2
 * before 1.33.0) */
static void
doh_h2_queued_free_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q1, q2;
	struct doh_query* d;
	struct doh_h2_conn* hc;
	uint8_t a[300];
	size_t len;
	nghttp2_settings_entry iv[1] = {{
		NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, 1}};
	unit_show_func("services/outside_network.c", "doh_h2 queued free");
	h2t_q_init(&q1, outnet, "one.example.", "dns12.example");
	h2t_q_init(&q2, outnet, "two.example.", "dns12.example");
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	unit_assert(nghttp2_submit_settings(srv.s, NGHTTP2_FLAG_NONE, iv, 1)
		== 0);
	h2t_exchange(hc, &srv);
	unit_assert(doh_h2_test_attach(hc, &q1.doh));
	d = h2t_heap_attach(hc, &q2);
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 1 && q1.doh.h2_sent);
	unit_assert(d->stream_id == 3 && !d->h2_sent);
	d->sq = NULL;
	doh_timer_cb(d); /* frees d */
	/* the server answers stream 1 */
	len = h2t_answer(&q1, a);
	h2t_respond(&srv, 1, "200", "application/dns-message", NULL, NULL,
		a, len, 0);
	h2t_exchange(hc, &srv);
	h2t_done(outnet, &q1, NETEVENT_NOERROR, 0);
	h2t_check_answer(&q1);
	/* the cancelled request never went out, the connection stays */
	unit_assert(srv.nreq == 1 && !srv.req[1]);
	unit_assert(hc->state == doh_h2_open && hc->num_queries == 0);
	unit_assert(outnet->doh_done_first == NULL);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	h2t_q_free(&q1); h2t_q_free(&q2);
}

/** a response header list above DOH_H2_MAX_HEADER_LIST resets the
 * stream; the query fails, the connection stays. With
 * nghttp2_option_set_max_settings, too many SETTINGS entries end the
 * session */
static void
doh_h2_header_limits_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q1, q2, q3;
	struct doh_h2_conn* hc;
	nghttp2_nv nv[24];
	char pad[4000];
	uint8_t a[300];
	size_t len, n;
	int32_t id;
	unit_show_func("services/outside_network.c", "doh_h2 header limits");
	h2t_q_init(&q1, outnet, "one.example.", "dns11.example");
	h2t_q_init(&q2, outnet, "two.example.", "dns11.example");
	h2t_q_init(&q3, outnet, "three.example.", "dns11.example");
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	h2t_exchange(hc, &srv);
	unit_assert(doh_h2_test_attach(hc, &q1.doh));
	unit_assert(doh_h2_test_attach(hc, &q2.doh));
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 2);
	/* 20 fields of 4000 bytes, about 80 KiB, in one block */
	memset(pad, 'a', sizeof(pad));
	nv[0].name = (uint8_t*)":status";
	nv[0].namelen = 7;
	nv[0].value = (uint8_t*)"200";
	nv[0].valuelen = 3;
	nv[0].flags = NGHTTP2_NV_FLAG_NONE;
	for(n = 1; n <= 20; n++) {
		nv[n].name = (uint8_t*)"x-pad";
		nv[n].namelen = 5;
		nv[n].value = (uint8_t*)pad;
		nv[n].valuelen = sizeof(pad);
		nv[n].flags = NGHTTP2_NV_FLAG_NO_INDEX;
	}
	id = q1.doh.stream_id;
	unit_assert(nghttp2_submit_headers(srv.s, NGHTTP2_FLAG_END_STREAM,
		id, NULL, nv, 21, NULL) >= 0);
	/* a small response on the other stream is fine */
	len = h2t_answer(&q2, a);
	h2t_respond(&srv, q2.doh.stream_id, "200", "application/dns-message",
		NULL, NULL, a, len, 0);
	h2t_exchange(hc, &srv);
	h2t_done(outnet, &q1, NETEVENT_CLOSED, 0);
	h2t_done(outnet, &q2, NETEVENT_NOERROR, 0);
	h2t_check_answer(&q2);
	unit_assert(srv.nrst >= 1 && srv.rst_id == id);
	unit_assert(hc->state == doh_h2_open && hc->num_queries == 0);
#if defined(HAVE_DECL_NGHTTP2_OPTION_SET_MAX_SETTINGS) && \
	HAVE_DECL_NGHTTP2_OPTION_SET_MAX_SETTINGS
	{
		/* one entry more than the 32 the client allows */
		nghttp2_settings_entry iv[33];
		for(n = 0; n < 33; n++) {
			iv[n].settings_id = NGHTTP2_SETTINGS_HEADER_TABLE_SIZE;
			iv[n].value = 4096;
		}
		unit_assert(doh_h2_test_attach(hc, &q3.doh));
		h2t_to_srv(hc, &srv);
		unit_assert(nghttp2_submit_settings(srv.s, NGHTTP2_FLAG_NONE,
			iv, 33) == 0);
		h2t_exchange(hc, &srv);
		/* the GOAWAY went out, the session ended */
		(void)doh_h2_test_recv(hc, a, 0);
		unit_assert(hc->state == doh_h2_dead);
		h2t_done(outnet, &q3, NETEVENT_CLOSED, 0);
	}
#endif
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	h2t_q_free(&q1); h2t_q_free(&q2); h2t_q_free(&q3);
}

/** a server that stops reading: requests cancelled before they leave
 * stay in the nghttp2 queue. The nghttp2 memory of a connection has a
 * cap; at the cap the connection dies, its memory is freed */
static void
doh_h2_mem_cap_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q;
	struct doh_h2_conn* hc;
	int i;
	unit_show_func("services/outside_network.c", "doh_h2 memory cap");
	h2t_q_init(&q, outnet, "one.example.", "dns13.example");
	hc = doh_h2_test_conn_new(outnet, &q.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	h2t_exchange(hc, &srv);
	/* from here on nothing moves to the server */
	for(i=0; i<100000 && hc->state != doh_h2_dead; i++) {
		unit_assert(doh_h2_test_attach(hc, &q.doh));
		if(q.doh.h2)
			doh_h2_test_cancel(&q.doh);
		/* DOH_H2_MEM_MAX */
		unit_assert(hc->mem <= 1024*1024);
		if(q.doh.on_done_list)
			h2t_done(outnet, &q, q.doh.done_error,
				q.doh.done_requeue);
	}
	unit_assert(hc->state == doh_h2_dead && i < 100000);
	unit_assert(hc->num_queries == 0 && !hc->in_tree);
	unit_assert(outnet->doh_done_first == NULL);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	h2t_q_free(&q);
}

/** a server that sends MAX_CONCURRENT_STREAMS 0 and GOAWAY(0) on every
 * connection, before it reads a request: the request never leaves, it
 * goes to a new connection, but not without end */
static void
doh_h2_requeue_cap_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q;
	struct doh_h2_conn* hc;
	const uint8_t* d;
	nghttp2_ssize m;
	int round;
	nghttp2_settings_entry iv[1] = {{
		NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, 0}};
	unit_show_func("services/outside_network.c", "doh_h2 requeue cap");
	h2t_q_init(&q, outnet, "one.example.", "dns14.example");
	for(round = 0; round < 3; round++) {
		hc = doh_h2_test_conn_new(outnet, &q.sq);
		unit_assert(hc);
		unit_assert(doh_h2_test_attach(hc, &q.doh));
		unit_assert(doh_h2_test_open(hc));
		unit_assert(q.doh.stream_id == 1 && !q.doh.h2_sent);
		h2t_srv_new(&srv);
		unit_assert(nghttp2_submit_settings(srv.s, NGHTTP2_FLAG_NONE,
			iv, 1) == 0);
		unit_assert(nghttp2_submit_goaway(srv.s, NGHTTP2_FLAG_NONE, 0,
			NGHTTP2_NO_ERROR, NULL, 0) == 0);
		while((m = nghttp2_session_mem_send2(srv.s, &d)) > 0)
			(void)doh_h2_test_recv(hc, d, (size_t)m);
		unit_assert(m == 0);
		unit_assert(hc->state == doh_h2_dead && hc->num_queries == 0);
		/* sent again twice; the third time the query fails */
		if(round < 2)
			h2t_done(outnet, &q, NETEVENT_NOERROR, 1);
		else	h2t_done(outnet, &q, NETEVENT_CLOSED, 0);
		unit_assert(!q.doh.h2_sent && !q.doh.h2_requeued);
		unit_assert(outnet->doh_done_first == NULL);
		nghttp2_session_del(srv.s);
		doh_h2_test_conn_free(hc);
		unit_assert(outnet->doh_h2_all == NULL);
	}
	h2t_q_free(&q);
}

/** the response buffer is made when the response body arrives, sized
 * to it, up to 65535 bytes; an attached query holds none */
static void
doh_h2_resp_alloc_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q1, q2, q3, q4;
	struct doh_h2_conn* hc;
	static uint8_t big[65536];
	uint8_t a[300];
	size_t l;
	nghttp2_nv nv[2] = {{(uint8_t*)":status", (uint8_t*)"200", 7, 3,
		NGHTTP2_NV_FLAG_NONE}, {(uint8_t*)"content-type",
		(uint8_t*)"application/dns-message", 12, 23,
		NGHTTP2_NV_FLAG_NONE}};
	unit_show_func("services/outside_network.c", "doh_h2 response buffer");
	h2t_q_init(&q1, outnet, "one.example.", "dns15.example");
	h2t_q_init(&q2, outnet, "two.example.", "dns15.example");
	h2t_q_init(&q3, outnet, "three.example.", "dns15.example");
	h2t_q_init(&q4, outnet, "four.example.", "dns15.example");
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_attach(hc, &q1.doh));
	unit_assert(doh_h2_test_attach(hc, &q2.doh));
	unit_assert(doh_h2_test_open(hc));
	unit_assert(doh_h2_test_attach(hc, &q3.doh));
	unit_assert(doh_h2_test_attach(hc, &q4.doh));
	h2t_srv_new(&srv);
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 4);
	unit_assert(!q1.doh.resp && !q2.doh.resp && !q3.doh.resp &&
		!q4.doh.resp);
	/* a 200 without a body: no buffer, the length check fails it */
	unit_assert(nghttp2_submit_headers(srv.s, NGHTTP2_FLAG_END_STREAM,
		q1.doh.stream_id, NULL, nv, 2, NULL) >= 0);
	h2t_exchange(hc, &srv);
	h2t_done(outnet, &q1, NETEVENT_NOERROR, 0);
	unit_assert(q1.doh.resp == NULL && q1.doh.h2_end);
	/* a small answer takes a small buffer */
	l = h2t_answer(&q2, a);
	h2t_respond(&srv, q2.doh.stream_id, "200", "application/dns-message",
		NULL, NULL, a, l, 0);
	h2t_exchange(hc, &srv);
	h2t_done(outnet, &q2, NETEVENT_NOERROR, 0);
	h2t_check_answer(&q2);
	unit_assert(sldns_buffer_capacity(q2.doh.resp) < 65535);
	/* 65535 bytes fit, 65536 do not */
	memset(big, 0x55, sizeof(big));
	h2t_respond(&srv, q3.doh.stream_id, "200", "application/dns-message",
		NULL, NULL, big, 65535, 0);
	h2t_respond(&srv, q4.doh.stream_id, "200", "application/dns-message",
		NULL, NULL, big, 65536, 0);
	h2t_exchange(hc, &srv);
	h2t_done(outnet, &q3, NETEVENT_NOERROR, 0);
	unit_assert(!q3.doh.resp_overflow &&
		sldns_buffer_limit(q3.doh.resp) == 65535 &&
		memcmp(sldns_buffer_begin(q3.doh.resp), big, 65535) == 0);
	h2t_done(outnet, &q4, NETEVENT_CLOSED, 0);
	unit_assert(q4.doh.resp_overflow);
	unit_assert(hc->state == doh_h2_open && hc->num_queries == 0);
	unit_assert(outnet->doh_done_first == NULL);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	h2t_q_free(&q1); h2t_q_free(&q2); h2t_q_free(&q3); h2t_q_free(&q4);
}

/** at most min(the server's MAX_CONCURRENT_STREAMS, 100) queries are
 * attached to a connection; room again wakes the waiting queries */
static void
doh_h2_stream_cap_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q1, qw;
	struct h2t_q* qs;
	struct doh_h2_conn* hc;
	uint8_t a[300];
	size_t l;
	int i;
	nghttp2_settings_entry iv[1] = {{
		NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, 1}};
	unit_show_func("services/outside_network.c", "doh_h2 stream cap");
	/* the server allows one stream */
	h2t_q_init(&q1, outnet, "one.example.", "dns16.example");
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	unit_assert(nghttp2_submit_settings(srv.s, NGHTTP2_FLAG_NONE, iv, 1)
		== 0);
	h2t_exchange(hc, &srv);
	unit_assert(doh_h2_test_has_room(hc));
	unit_assert(doh_h2_test_attach(hc, &q1.doh));
	unit_assert(!doh_h2_test_has_room(hc));
	/* a query waits; the end of the stream wakes it */
	outnet->doh_start_timer = comm_timer_create(outnet->base,
		doh_start_timer_cb, outnet);
	unit_assert(outnet->doh_start_timer);
	h2t_q_init(&qw, outnet, "wait.example.", "dns16.example");
	doh_h2_test_wait_add(hc, &qw.doh);
	h2t_exchange(hc, &srv);
	unit_assert(!comm_timer_is_set(outnet->doh_start_timer));
	l = h2t_answer(&q1, a);
	h2t_respond(&srv, 1, "200", "application/dns-message", NULL, NULL,
		a, l, 0);
	h2t_exchange(hc, &srv);
	h2t_done(outnet, &q1, NETEVENT_NOERROR, 0);
	h2t_check_answer(&q1);
	unit_assert(doh_h2_test_has_room(hc));
	unit_assert(comm_timer_is_set(outnet->doh_start_timer));
	doh_test_wait_remove(outnet, &qw.doh);
	comm_timer_delete(outnet->doh_start_timer);
	outnet->doh_start_timer = NULL;
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	h2t_q_free(&q1);

	/* the server allows none: no room, also without queries */
	iv[0].value = 0;
	h2t_q_init(&q1, outnet, "one.example.", "dns16.example");
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_open(hc));
	unit_assert(doh_h2_test_has_room(hc));
	h2t_srv_new(&srv);
	unit_assert(nghttp2_submit_settings(srv.s, NGHTTP2_FLAG_NONE, iv, 1)
		== 0);
	h2t_exchange(hc, &srv);
	unit_assert(!doh_h2_test_has_room(hc) && hc->num_queries == 0);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);

	/* the server allows any number: 100 */
	qs = (struct h2t_q*)calloc(101, sizeof(*qs));
	unit_assert(qs);
	h2t_q_init(&qs[0], outnet, "q.example.", "dns16.example");
	hc = doh_h2_test_conn_new(outnet, &qs[0].sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	h2t_exchange(hc, &srv);
	for(i=0; i<100; i++) {
		if(i > 0)
			h2t_q_init(&qs[i], outnet, "q.example.",
				"dns16.example");
		unit_assert(doh_h2_test_has_room(hc));
		unit_assert(doh_h2_test_attach(hc, &qs[i].doh));
	}
	unit_assert(!doh_h2_test_has_room(hc) && hc->num_queries == 100);
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 100);
	/* all 100 in flight are well below the nghttp2 memory cap */
	unit_assert(hc->mem < 512*1024);
	for(i=0; i<100; i++)
		doh_h2_test_cancel(&qs[i].doh);
	h2t_exchange(hc, &srv);
	unit_assert(doh_h2_test_has_room(hc) && hc->num_queries == 0);
	unit_assert(hc->state == doh_h2_open && srv.nrst == 100);
	unit_assert(outnet->doh_done_first == NULL);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	for(i=0; i<100; i++)
		h2t_q_free(&qs[i]);
	free(qs);
}

/** output that is not written: the write timer runs, other frames from
 * the server do not stop it; when it fires the connection dies */
static void
doh_h2_write_stall_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q1;
	struct doh_h2_conn* hc;
	uint8_t a[1];
	unit_show_func("services/outside_network.c", "doh_h2 write stall");
	h2t_q_init(&q1, outnet, "one.example.", "dns17.example");
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	h2t_exchange(hc, &srv);
	unit_assert(doh_h2_test_attach(hc, &q1.doh));
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 1);
	unit_assert(!comm_timer_is_set(hc->write_timer));
	/* the socket takes no more: output is left in the buffer. A test
	 * connection has no SSL, nothing writes it */
	hc->out_len = 10;
	hc->out_off = 2;
	unit_assert(doh_h2_test_recv(hc, a, 0));
	unit_assert(comm_timer_is_set(hc->write_timer));
	/* the server sends a frame; the timer runs on */
	unit_assert(nghttp2_submit_ping(srv.s, NGHTTP2_FLAG_NONE, NULL) == 0);
	h2t_from_srv(hc, &srv);
	unit_assert(comm_timer_is_set(hc->write_timer));
	/* all written: it stops */
	hc->out_off = hc->out_len;
	unit_assert(doh_h2_test_recv(hc, a, 0));
	unit_assert(!comm_timer_is_set(hc->write_timer));
	hc->out_off = 2;
	unit_assert(doh_h2_test_recv(hc, a, 0));
	unit_assert(comm_timer_is_set(hc->write_timer));
	doh_h2_write_timer_cb(hc);
	unit_assert(hc->state == doh_h2_dead && !hc->in_tree);
	unit_assert(!comm_timer_is_set(hc->write_timer));
	h2t_done(outnet, &q1, NETEVENT_TIMEOUT, 0);
	unit_assert(outnet->doh_done_first == NULL);
	hc->out_len = hc->out_off = 0;
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	h2t_q_free(&q1);
}

/** cycles in doh_h2_soak_test */
#define H2T_SOAK 3000

/** many answered and some cancelled streams on one connection with a
 * server that reads: the nghttp2 memory of the connection stays flat,
 * far from DOH_H2_MEM_MAX. Fewer than 1000 cancels: the nghttp2 server
 * ends a session after a burst of 1000 RST_STREAM (rapid reset) */
static void
doh_h2_soak_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q;
	struct doh_h2_conn* hc;
	struct h2t_src b;
	nghttp2_data_provider2 prd;
	nghttp2_nv nv[2] = {{(uint8_t*)":status", (uint8_t*)"200", 7, 3,
		NGHTTP2_NV_FLAG_NONE}, {(uint8_t*)"content-type",
		(uint8_t*)"application/dns-message", 12, 23,
		NGHTTP2_NV_FLAG_NONE}};
	uint8_t a[300];
	size_t l, m100 = 0;
	int i;
	unit_show_func("services/outside_network.c", "doh_h2 memory soak");
	h2t_q_init(&q, outnet, "one.example.", "dns18.example");
	hc = doh_h2_test_conn_new(outnet, &q.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	h2t_exchange(hc, &srv);
	l = h2t_answer(&q, a);
	for(i=0; i<H2T_SOAK; i++) {
		unit_assert(doh_h2_test_attach(hc, &q.doh));
		h2t_exchange(hc, &srv);
		unit_assert(q.doh.h2_sent);
		if(i%8 != 3 || i >= 7200) {
			/* answered */
			b.p = a; b.len = l; b.off = 0; b.trailer = 0;
			memset(&prd, 0, sizeof(prd));
			prd.source.ptr = &b;
			prd.read_callback = h2t_srv_read;
			unit_assert(nghttp2_submit_response2(srv.s,
				q.doh.stream_id, nv, 2, &prd) == 0);
			h2t_exchange(hc, &srv);
			h2t_done(outnet, &q, NETEVENT_NOERROR, 0);
		} else {
			/* sent, then cancelled; the server reads the RST */
			doh_h2_test_cancel(&q.doh);
			h2t_exchange(hc, &srv);
		}
		q.doh.h2_tries = 0;
		if(i == 100)
			m100 = hc->mem;
	}
	h2t_check_answer(&q);
	unit_assert(hc->state == doh_h2_open && hc->num_queries == 0);
	unit_assert(hc->mem <= m100 + 4096 && hc->mem < 128*1024);
	unit_assert(outnet->doh_done_first == NULL);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	h2t_q_free(&q);
}

/** all slots in use and queries wait: an idle connection is closed to
 * free its slot, but not when a waiting query is for that connection */
static void
doh_h2_idle_waiter_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q1, qw, qo;
	struct doh_h2_conn* hc;
	uint8_t a[1];
	unit_show_func("services/outside_network.c", "doh_h2 idle with waiters");
	h2t_q_init(&q1, outnet, "one.example.", "dns19.example");
	h2t_q_init(&qw, outnet, "wait.example.", "dns19.example");
	h2t_q_init(&qo, outnet, "other.example.", "dns20.example");
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	h2t_exchange(hc, &srv);
	outnet->num_tcp = 1;
	outnet->doh_num_active = 1;
	/* the waiter is for this connection: it stays */
	doh_h2_test_wait_add(hc, &qw.doh);
	unit_assert(doh_h2_test_recv(hc, a, 0));
	unit_assert(hc->state == doh_h2_open && hc->in_tree);
	doh_test_wait_remove(outnet, &qw.doh);
	/* the waiter is for another server: it closes */
	doh_test_wait_add(outnet, &qo.doh);
	(void)doh_h2_test_recv(hc, a, 0);
	unit_assert(hc->state == doh_h2_dead && !hc->in_tree);
	doh_test_wait_remove(outnet, &qo.doh);
	outnet->num_tcp = 0;
	outnet->doh_num_active = 0;
	unit_assert(outnet->doh_done_first == NULL);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	h2t_q_free(&q1);
}

/** queries that wait for a stream on a full pooled connection wait on
 * the list of that connection, not on the outnet wait list: they do not
 * hold back queries that need a free slot. The end of a stream, or a
 * later SETTINGS that raises MAX_CONCURRENT_STREAMS, starts them, in
 * order; when the connection leaves the pool they go to the front of
 * the outnet wait list */
static void
doh_h2_wait_split_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q1, qw, qw2, qw3;
	struct doh_h2_conn* hc;
	uint8_t a[300];
	size_t l;
	nghttp2_settings_entry iv[1] = {{
		NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, 1}};
	unit_show_func("services/outside_network.c", "doh_h2 stream waiters");
	outnet->doh_start_timer = comm_timer_create(outnet->base,
		doh_start_timer_cb, outnet);
	unit_assert(outnet->doh_start_timer);
	h2t_q_init(&q1, outnet, "one.example.", "dns21.example");
	h2t_q_init(&qw, outnet, "wait.example.", "dns21.example");
	h2t_q_init(&qw2, outnet, "wait2.example.", "dns21.example");
	h2t_q_init(&qw3, outnet, "wait3.example.", "dns21.example");
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	unit_assert(nghttp2_submit_settings(srv.s, NGHTTP2_FLAG_NONE, iv, 1)
		== 0);
	h2t_exchange(hc, &srv);
	/* the connection holds one of two slots, one slot is free */
	outnet->num_tcp = 2;
	outnet->doh_num_active = 1;
	unit_assert(doh_h2_test_dispatch(&q1.doh) && q1.doh.h2 == hc);
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 1);
	/* the server allows one stream: the others wait on the connection;
	 * the outnet wait list stays empty, so a query for another server
	 * still takes the free slot (slot && !doh_wait_first) */
	unit_assert(doh_h2_test_dispatch(&qw.doh));
	unit_assert(doh_h2_test_dispatch(&qw2.doh));
	unit_assert(qw.doh.on_wait_list && qw2.doh.on_wait_list);
	unit_assert(outnet->doh_wait_first == NULL);
	unit_assert(qw.doh.wait_h2 == hc && qw2.doh.wait_h2 == hc);
	unit_assert(hc->w_first == &qw.doh && hc->w_last == &qw2.doh);
	h2t_exchange(hc, &srv);
	unit_assert(!comm_timer_is_set(outnet->doh_start_timer));
	/* the stream ends: the first waiter attaches at the start run, the
	 * second one waits on */
	l = h2t_answer(&q1, a);
	h2t_respond(&srv, q1.doh.stream_id, "200", "application/dns-message",
		NULL, NULL, a, l, 0);
	h2t_exchange(hc, &srv);
	h2t_done(outnet, &q1, NETEVENT_NOERROR, 0);
	h2t_check_answer(&q1);
	unit_assert(comm_timer_is_set(outnet->doh_start_timer));
	doh_start_timer_cb(outnet);
	comm_timer_disable(outnet->doh_start_timer);
	unit_assert(qw.doh.h2 == hc && !qw.doh.on_wait_list);
	unit_assert(qw2.doh.on_wait_list && hc->w_first == &qw2.doh);
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 2);
	unit_assert(!comm_timer_is_set(outnet->doh_start_timer));
	/* a later SETTINGS raises the limit: the waiter attaches */
	iv[0].value = 3;
	unit_assert(nghttp2_submit_settings(srv.s, NGHTTP2_FLAG_NONE, iv, 1)
		== 0);
	h2t_exchange(hc, &srv);
	unit_assert(comm_timer_is_set(outnet->doh_start_timer));
	doh_start_timer_cb(outnet);
	comm_timer_disable(outnet->doh_start_timer);
	unit_assert(qw2.doh.h2 == hc && hc->w_first == NULL);
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 3);
	/* a new query does not go ahead of one that waits: with room, it
	 * waits behind it */
	iv[0].value = 2;
	unit_assert(nghttp2_submit_settings(srv.s, NGHTTP2_FLAG_NONE, iv, 1)
		== 0);
	h2t_exchange(hc, &srv);
	unit_assert(doh_h2_test_dispatch(&qw3.doh));
	unit_assert(qw3.doh.on_wait_list && hc->w_first == &qw3.doh);
	/* the connection leaves the pool: its waiter goes to the front of
	 * the outnet wait list, and a start run comes */
	unit_assert(doh_h2_test_dispatch(&q1.doh));
	unit_assert(q1.doh.wait_h2 == hc && hc->w_last == &q1.doh);
	doh_h2_test_pool_remove(hc);
	unit_assert(hc->w_first == NULL && !hc->in_tree);
	unit_assert(outnet->doh_wait_first == &qw3.doh &&
		outnet->doh_wait_last == &q1.doh);
	unit_assert(qw3.doh.on_wait_list && qw3.doh.wait_h2 == NULL);
	unit_assert(comm_timer_is_set(outnet->doh_start_timer));
	comm_timer_disable(outnet->doh_start_timer);
	doh_test_wait_remove(outnet, &qw3.doh);
	doh_test_wait_remove(outnet, &q1.doh);
	unit_assert(outnet->doh_wait_first == NULL &&
		outnet->doh_wait_last == NULL);
	doh_h2_test_cancel(&qw.doh);
	doh_h2_test_cancel(&qw2.doh);
	unit_assert(hc->state == doh_h2_dead);
	outnet->num_tcp = 0;
	outnet->doh_num_active = 0;
	unit_assert(outnet->doh_done_first == NULL);
	comm_timer_delete(outnet->doh_start_timer);
	outnet->doh_start_timer = NULL;
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	h2t_q_free(&q1); h2t_q_free(&qw); h2t_q_free(&qw2);
	h2t_q_free(&qw3);
}

/** body source that sends all its data, but without END_STREAM */
static nghttp2_ssize
h2t_hold_read(nghttp2_session* ATTR_UNUSED(s), int32_t ATTR_UNUSED(id),
	uint8_t* buf, size_t length, uint32_t* flags,
	nghttp2_data_source* source, void* ATTR_UNUSED(arg))
{
	struct h2t_src* b = (struct h2t_src*)source->ptr;
	size_t n = b->len - b->off;
	if(n > length)
		n = length;
	memcpy(buf, b->p + b->off, n);
	b->off += n;
	if(b->off == b->len)
		*flags |= NGHTTP2_DATA_FLAG_EOF |
			NGHTTP2_DATA_FLAG_NO_END_STREAM;
	return (nghttp2_ssize)n;
}

/** the response buffers of the queries on one connection are bounded:
 * a server that sends large bodies on every stream and never ends them
 * makes the queries over the budget fail, not hold 64 KiB each */
static void
doh_h2_resp_budget_test(struct outside_network* outnet)
{
#define H2T_NB 24
	struct h2t_srv srv;
	struct h2t_q* qs;
	struct h2t_src* src;
	struct doh_h2_conn* hc;
	static uint8_t big[40000];
	nghttp2_data_provider2 prd;
	nghttp2_nv nv[2] = {{(uint8_t*)":status", (uint8_t*)"200", 7, 3,
		NGHTTP2_NV_FLAG_NONE}, {(uint8_t*)"content-type",
		(uint8_t*)"application/dns-message", 12, 23,
		NGHTTP2_NV_FLAG_NONE}};
	int i, failed = 0, held = 0;
	unit_show_func("services/outside_network.c",
		"doh_h2 response buffer budget");
	qs = (struct h2t_q*)calloc(H2T_NB, sizeof(*qs));
	src = (struct h2t_src*)calloc(H2T_NB, sizeof(*src));
	unit_assert(qs && src);
	memset(big, 0x33, sizeof(big));
	h2t_q_init(&qs[0], outnet, "q.example.", "dns22.example");
	hc = doh_h2_test_conn_new(outnet, &qs[0].sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	h2t_exchange(hc, &srv);
	for(i=0; i<H2T_NB; i++) {
		if(i > 0)
			h2t_q_init(&qs[i], outnet, "q.example.",
				"dns22.example");
		unit_assert(doh_h2_test_attach(hc, &qs[i].doh));
	}
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == H2T_NB);
	/* 40000 bytes on every stream, never ended: a buffer of 65535 */
	for(i=0; i<H2T_NB; i++) {
		src[i].p = big;
		src[i].len = sizeof(big);
		prd.source.ptr = &src[i];
		prd.read_callback = h2t_hold_read;
		unit_assert(nghttp2_submit_response2(srv.s,
			qs[i].doh.stream_id, nv, 2, &prd) == 0);
	}
	h2t_exchange(hc, &srv);
	unit_assert(hc->state == doh_h2_open);
	unit_assert(hc->resp_mem <= 1024*1024);
	for(i=0; i<H2T_NB; i++) {
		if(qs[i].doh.on_done_list) {
			h2t_done(outnet, &qs[i], NETEVENT_CLOSED, 0);
			unit_assert(qs[i].doh.resp_overflow);
			failed++;
		} else {
			unit_assert(qs[i].doh.h2 == hc && qs[i].doh.resp &&
				sldns_buffer_position(qs[i].doh.resp) ==
				sizeof(big));
			held++;
		}
	}
	/* 16 buffers of 65535 fit in 1 MiB, the rest fail */
	unit_assert(held == 16 && failed == H2T_NB - 16);
	unit_assert(srv.nrst == failed);
	for(i=0; i<H2T_NB; i++)
		if(qs[i].doh.h2)
			doh_h2_test_cancel(&qs[i].doh);
	unit_assert(hc->resp_mem == 0 && hc->num_queries == 0);
	unit_assert(outnet->doh_done_first == NULL);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	for(i=0; i<H2T_NB; i++)
		h2t_q_free(&qs[i]);
	free(qs);
	free(src);
#undef H2T_NB
}

/** a full connection (100 queries) makes a new one only while the
 * server has fewer than two open connections: one server that holds
 * its streams cannot take every slot */
static void
doh_h2_conn_cap_test(struct outside_network* outnet)
{
	struct h2t_srv srv, srv2;
	struct h2t_q* qs;
	struct doh_h2_conn* hc, *other;
	int i;
	unit_show_func("services/outside_network.c", "doh_h2 connections "
		"per server");
	qs = (struct h2t_q*)calloc(200, sizeof(*qs));
	unit_assert(qs);
	for(i=0; i<200; i++)
		h2t_q_init(&qs[i], outnet, "q.example.", "dns23.example");
	hc = doh_h2_test_conn_new(outnet, &qs[0].sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	h2t_exchange(hc, &srv);
	for(i=0; i<99; i++)
		unit_assert(doh_h2_test_attach(hc, &qs[i].doh));
	unit_assert(doh_h2_test_has_room(hc));
	unit_assert(!doh_h2_test_full_new_conn(hc, 1));
	unit_assert(doh_h2_test_attach(hc, &qs[99].doh));
	unit_assert(!doh_h2_test_has_room(hc));
	/* full at 100 and the only connection: a free slot opens another */
	unit_assert(doh_h2_test_full_new_conn(hc, 1));
	unit_assert(!doh_h2_test_full_new_conn(hc, 0));
	/* that one takes its place in the pool, and is full too */
	doh_h2_test_pool_remove(hc);
	other = doh_h2_test_conn_new(outnet, &qs[100].sq);
	unit_assert(other);
	unit_assert(doh_h2_test_open(other));
	h2t_srv_new(&srv2);
	h2t_exchange(other, &srv2);
	for(i=100; i<200; i++)
		unit_assert(doh_h2_test_attach(other, &qs[i].doh));
	unit_assert(!doh_h2_test_has_room(other));
	/* two open connections to the server: no third one */
	unit_assert(hc->state == doh_h2_open && !hc->in_tree);
	unit_assert(!doh_h2_test_full_new_conn(other, 1));
	/* the first one closes when its queries are done; then there is
	 * room for another again */
	for(i=0; i<100; i++)
		doh_h2_test_cancel(&qs[i].doh);
	unit_assert(hc->state == doh_h2_dead);
	unit_assert(doh_h2_test_full_new_conn(other, 1));
	for(i=100; i<200; i++)
		doh_h2_test_cancel(&qs[i].doh);
	unit_assert(other->state == doh_h2_open && other->num_queries == 0);
	unit_assert(outnet->doh_done_first == NULL);
	nghttp2_session_del(srv.s);
	nghttp2_session_del(srv2.s);
	doh_h2_test_conn_free(hc);
	doh_h2_test_conn_free(other);
	unit_assert(outnet->doh_h2_all == NULL);
	for(i=0; i<200; i++)
		h2t_q_free(&qs[i]);
	free(qs);
}

/** a header block with more than 8 CONTINUATION frames closes the
 * connection, before nghttp2 sees it, whatever the nghttp2 version;
 * 8 are fine */
static void
doh_h2_continuation_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q1;
	struct doh_h2_conn* hc;
	uint8_t f[9*11+1];
	size_t n;
	int i;
	unit_show_func("services/outside_network.c", "doh_h2 CONTINUATION "
		"flood");
	h2t_q_init(&q1, outnet, "one.example.", "dns24.example");
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	h2t_exchange(hc, &srv);
	unit_assert(doh_h2_test_attach(hc, &q1.doh));
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 1 && q1.doh.stream_id == 1);
	/* HEADERS :status 200 (HPACK 0x88), then 8 empty CONTINUATION
	 * frames, the last with END_HEADERS */
	n = 0;
	f[n++] = 0; f[n++] = 0; f[n++] = 1; f[n++] = NGHTTP2_HEADERS;
	f[n++] = 0; f[n++] = 0; f[n++] = 0; f[n++] = 0; f[n++] = 1;
	f[n++] = 0x88;
	for(i=0; i<8; i++) {
		f[n++] = 0; f[n++] = 0; f[n++] = 0;
		f[n++] = NGHTTP2_CONTINUATION;
		f[n++] = (i==7)?NGHTTP2_FLAG_END_HEADERS:0;
		f[n++] = 0; f[n++] = 0; f[n++] = 0; f[n++] = 1;
	}
	/* in two reads, the HEADERS frame header split in them */
	unit_assert(doh_h2_test_recv(hc, f, 4));
	unit_assert(doh_h2_test_recv(hc, f+4, n-4));
	unit_assert(hc->state == doh_h2_open && q1.doh.http_status == 200);
	unit_assert(hc->f_cont == 8);
	/* trailers, HEADERS with END_STREAM, then 9 CONTINUATION frames,
	 * in one read: the count here closes the connection before
	 * nghttp2 sees any of it, whatever its own limit */
	n = 0;
	f[n++] = 0; f[n++] = 0; f[n++] = 0; f[n++] = NGHTTP2_HEADERS;
	f[n++] = NGHTTP2_FLAG_END_STREAM;
	f[n++] = 0; f[n++] = 0; f[n++] = 0; f[n++] = 1;
	for(i=0; i<9; i++) {
		f[n++] = 0; f[n++] = 0; f[n++] = 0;
		f[n++] = NGHTTP2_CONTINUATION;
		f[n++] = 0;
		f[n++] = 0; f[n++] = 0; f[n++] = 0; f[n++] = 1;
	}
	unit_assert(!doh_h2_test_recv(hc, f, n));
	unit_assert(hc->state == doh_h2_dead && hc->f_cont == 9);
	h2t_done(outnet, &q1, NETEVENT_CLOSED, 0);
	unit_assert(outnet->doh_done_first == NULL);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	h2t_q_free(&q1);
}

/** count the times s is in the file f; the file size in *bytes */
static int
h2t_log_count(FILE* f, const char* s, long* bytes)
{
	char* buf, *p;
	long len;
	int count = 0;
	fflush(f);
	unit_assert(fseek(f, 0, SEEK_END) == 0);
	len = ftell(f);
	unit_assert(len >= 0);
	*bytes = len;
	buf = (char*)malloc((size_t)len+1);
	unit_assert(buf);
	rewind(f);
	unit_assert(fread(buf, 1, (size_t)len, f) == (size_t)len);
	buf[len] = 0;
	for(p = strstr(buf, s); p; p = strstr(p+1, s))
		count++;
	free(buf);
	return count;
}

/** a server that repeats bad header fields and GOAWAY: each is logged
 * once, with a short excerpt of the value, not once per field */
static void
doh_h2_log_test(struct outside_network* outnet)
{
	struct h2t_srv srv;
	struct h2t_q q1;
	struct doh_h2_conn* hc;
	nghttp2_nv nv[64];
	char pad[1000];
	FILE* lf;
	int oldv = verbosity;
	size_t n, i;
	long bytes = 0;
	int32_t id;
	unit_show_func("services/outside_network.c", "doh_h2 log once");
	h2t_q_init(&q1, outnet, "one.example.", "dns11.example");
	hc = doh_h2_test_conn_new(outnet, &q1.sq);
	unit_assert(hc);
	unit_assert(doh_h2_test_open(hc));
	h2t_srv_new(&srv);
	h2t_exchange(hc, &srv);
	unit_assert(doh_h2_test_attach(hc, &q1.doh));
	h2t_exchange(hc, &srv);
	unit_assert(srv.nreq == 1);
	id = q1.doh.stream_id;
	memset(pad, 'b', sizeof(pad));
	/* :status, a good content-type, 40 repeats of 1000 bytes and 10
	 * bad Age fields of 1000 bytes: about 51 KiB, under the 64 KiB
	 * header list cap */
	memset(nv, 0, sizeof(nv));
	n = 0;
	nv[n].name = (uint8_t*)":status"; nv[n].namelen = 7;
	nv[n].value = (uint8_t*)"200"; nv[n].valuelen = 3; n++;
	nv[n].name = (uint8_t*)"content-type"; nv[n].namelen = 12;
	nv[n].value = (uint8_t*)"application/dns-message";
	nv[n].valuelen = 23; n++;
	for(i = 0; i < 40; i++) {
		nv[n].name = (uint8_t*)"content-type"; nv[n].namelen = 12;
		nv[n].value = (uint8_t*)pad; nv[n].valuelen = sizeof(pad);
		nv[n].flags = NGHTTP2_NV_FLAG_NO_INDEX;
		n++;
	}
	for(i = 0; i < 10; i++) {
		nv[n].name = (uint8_t*)"age"; nv[n].namelen = 3;
		nv[n].value = (uint8_t*)pad; nv[n].valuelen = sizeof(pad);
		nv[n].flags = NGHTTP2_NV_FLAG_NO_INDEX;
		n++;
	}
	lf = tmpfile();
	unit_assert(lf);
	log_file(lf);
	verbosity = VERB_ALGO;
	unit_assert(nghttp2_submit_headers(srv.s, NGHTTP2_FLAG_END_STREAM,
		id, NULL, nv, n, NULL) >= 0);
	h2t_exchange(hc, &srv);
	/* GOAWAY twice */
	unit_assert(nghttp2_submit_goaway(srv.s, NGHTTP2_FLAG_NONE, id,
		NGHTTP2_NO_ERROR, NULL, 0) == 0);
	h2t_exchange(hc, &srv);
	unit_assert(nghttp2_submit_goaway(srv.s, NGHTTP2_FLAG_NONE, id,
		NGHTTP2_NO_ERROR, NULL, 0) == 0);
	h2t_exchange(hc, &srv);
	verbosity = oldv;
	log_file(stderr);
	h2t_done(outnet, &q1, NETEVENT_CLOSED, 0);
	unit_assert(h2t_log_count(lf, "repeated content-type", &bytes) == 1);
	unit_assert(h2t_log_count(lf, "ignored invalid age", &bytes) == 1);
	unit_assert(h2t_log_count(lf, "GOAWAY received", &bytes) == 1);
	/* at most a 64 byte excerpt of a value is logged */
	pad[65] = 0;
	unit_assert(h2t_log_count(lf, pad, &bytes) == 0);
	unit_assert(bytes < 8192);
	fclose(lf);
	nghttp2_session_del(srv.s);
	doh_h2_test_conn_free(hc);
	unit_assert(outnet->doh_h2_all == NULL);
	h2t_q_free(&q1);
}

/** HTTP/2 client tests, with an outside network of only what the
 * HTTP/2 layer uses */
static void
doh_h2_test(void)
{
	struct outside_network outnet;
	struct comm_base* base = comm_base_create(0);
	struct timeval now;
	time_t secs;
	unit_assert(base);
	memset(&outnet, 0, sizeof(outnet));
	memset(&now, 0, sizeof(now));
	secs = 1000;
	now.tv_sec = secs;
	outnet.base = base;
	outnet.now_tv = &now;
	outnet.now_secs = &secs;
	outnet.https_upstream_idle_timeout = 30000;
	outnet.doh_h2_pool = rbtree_create(doh_h2_key_cmp);
	outnet.doh_h1_only = rbtree_create(doh_h2_key_cmp);
	outnet.doh_done_timer = comm_timer_create(base, doh_done_timer_cb,
		&outnet);
	unit_assert(outnet.doh_h2_pool && outnet.doh_h1_only &&
		outnet.doh_done_timer);
	doh_h2_basic_test(&outnet);
	doh_h2_goaway_test(&outnet);
	doh_h2_drain_all_test(&outnet);
	doh_h2_limits_test(&outnet);
	doh_h2_deadline_test(&outnet);
	doh_h2_frames_test(&outnet);
	doh_h1_only_test(&outnet);
	doh_h2_preface_test(&outnet);
	doh_h2_goaway_held_test(&outnet);
	doh_h2_body_test(&outnet);
	doh_h2_user_data_test(&outnet);
	doh_h2_queued_free_test(&outnet);
	doh_h2_header_limits_test(&outnet);
	doh_h2_mem_cap_test(&outnet);
	doh_h2_requeue_cap_test(&outnet);
	doh_h2_resp_alloc_test(&outnet);
	doh_h2_stream_cap_test(&outnet);
	doh_h2_write_stall_test(&outnet);
	doh_h2_soak_test(&outnet);
	doh_h2_idle_waiter_test(&outnet);
	doh_h2_log_test(&outnet);
	doh_h2_wait_split_test(&outnet);
	doh_h2_resp_budget_test(&outnet);
	doh_h2_conn_cap_test(&outnet);
	doh_h2_continuation_test(&outnet);
	unit_assert(outnet.doh_h2_pool->count == 0);
	unit_assert(outnet.doh_h1_only->count == 0);
	free(outnet.doh_h2_pool);
	free(outnet.doh_h1_only);
	comm_timer_delete(outnet.doh_done_timer);
	comm_base_delete(base);
}
#endif /* USE_DOH_UPSTREAM_H2 */

/** DNS-over-HTTPS upstream unit tests */
void doh_test(void)
{
	doh_port_test();
	doh_request_test();
	doh_user_agent_test();
	doh_timeout_test();
	doh_age_test();
	doh_age_sections_test();
	doh_question_test();
	doh_header_test();
#ifndef USE_WINSOCK
	doh_h1_read_test();
#endif
	doh_servicedcmp_test();
	doh_config_test();
	doh_ua_config_test();
	doh_wait_list_test();
#ifdef USE_DOH_UPSTREAM_H2
	doh_h2_test();
#endif
}
