/*
 * services/outside_network.c - implement sending of queries and wait answer.
 *
 * Copyright (c) 2007, NLnet Labs. All rights reserved.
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
 * This file has functions to send queries to authoritative servers and
 * wait for the pending answer events.
 */
#include "config.h"
#include <ctype.h>
#ifdef HAVE_SYS_TYPES_H
#  include <sys/types.h>
#endif
#include <sys/time.h>
#include "services/outside_network.h"
#include "services/listen_dnsport.h"
#include "services/cache/infra.h"
#include "iterator/iterator.h"
#include "util/data/msgparse.h"
#include "util/data/msgreply.h"
#include "util/data/msgencode.h"
#include "util/data/dname.h"
#include "util/netevent.h"
#include "util/log.h"
#include "util/net_help.h"
#include "util/random.h"
#include "util/fptr_wlist.h"
#include "util/edns.h"
#include "sldns/sbuffer.h"
#include "dnstap/dnstap.h"
#ifdef HAVE_OPENSSL_SSL_H
#include <openssl/ssl.h>
#endif
#ifdef HAVE_X509_VERIFY_PARAM_SET1_HOST
#include <openssl/x509v3.h>
#endif
#ifdef USE_DOH_UPSTREAM_H2
#include <openssl/err.h>
#include <nghttp2/nghttp2.h>
/* nghttp2 without the nghttp2_ssize API (added in 1.60): use the ssize_t
 * API, as the server code in util/netevent.c does; the newer one is kept
 * where it exists, since nghttp2 deprecates the old one. */
#if !defined(HAVE_DECL_NGHTTP2_SESSION_MEM_RECV2) || \
	!HAVE_DECL_NGHTTP2_SESSION_MEM_RECV2
typedef ssize_t nghttp2_ssize;
#define nghttp2_data_provider2 nghttp2_data_provider
#define nghttp2_session_mem_recv2 nghttp2_session_mem_recv
#define nghttp2_session_mem_send2 nghttp2_session_mem_send
#define nghttp2_submit_request2 nghttp2_submit_request
#endif
#ifdef USE_WINSOCK
#include "util/ub_event.h"
#endif
#endif

#ifdef HAVE_NETDB_H
#include <netdb.h>
#endif
#include <fcntl.h>

/** number of times to retry making a random ID that is unique. */
#define MAX_ID_RETRY 1000
/** number of times to retry finding interface, port that can be opened. */
#define MAX_PORT_RETRY 10000
/** number of retries on outgoing UDP queries */
#define OUTBOUND_UDP_RETRY 1

/** initiate TCP transaction for serviced query */
static void serviced_tcp_initiate(struct serviced_query* sq, sldns_buffer* buff);
/** with a fd available, randomize and send UDP */
static int randomize_and_send_udp(struct pending* pend, sldns_buffer* packet,
	int timeout);

/** select a DNS ID for a TCP stream */
static uint16_t tcp_select_id(struct outside_network* outnet,
	struct reuse_tcp* reuse);

/** Perform serviced query UDP sending operation */
static int serviced_udp_send(struct serviced_query* sq, sldns_buffer* buff);

/** Send serviced query over TCP return false on initial failure */
static int serviced_tcp_send(struct serviced_query* sq, sldns_buffer* buff);

/** call the callbacks for a serviced query */
static void serviced_callbacks(struct serviced_query* sq, int error,
	struct comm_point* c, struct comm_reply* rep);

/** Send serviced query over DNS-over-HTTPS, return false on initial
 * failure */
static int serviced_doh_send(struct serviced_query* sq, sldns_buffer* buff);

/** Close and free a DNS-over-HTTPS query (it must be detached from its
 * serviced query), and start waiting queries if a slot frees up */
static void doh_query_delete(struct doh_query* doh);

/** Close and free every DNS-over-HTTPS query, for teardown */
static void doh_pool_delete(struct outside_network* outnet);

/** Unlink a DNS-over-HTTPS query from the done list */
static void doh_done_unlink(struct outside_network* outnet,
	struct doh_query* doh);

/** Start a DNS-over-HTTPS query on HTTP/2 or HTTP/1.1, or let it wait */
static int doh_dispatch(struct doh_query* doh, int from_wait);

/** True if a waiting DNS-over-HTTPS query can start now */
static int doh_can_start(struct outside_network* outnet,
	struct doh_query* doh);

#ifdef USE_DOH_UPSTREAM_H2
/** Unlink a DNS-over-HTTPS query from its HTTP/2 connection */
static void doh_h2_detach(struct doh_query* doh, int rst);
/** Do the I/O of an HTTP/2 DNS-over-HTTPS connection */
static void doh_h2_pump(struct doh_h2_conn* hc);
/** The HTTP/2 connection is dead, fail its queries */
static void doh_h2_kill(struct doh_h2_conn* hc, int error);
/** Send a PING to see if the HTTP/2 connection is alive */
static void doh_h2_ping(struct doh_h2_conn* hc);
/** Free an HTTP/2 DNS-over-HTTPS connection */
static void doh_h2_conn_free(struct doh_h2_conn* hc);
/** Memory of the HTTP/2 DNS-over-HTTPS connections */
static size_t doh_h2_get_mem(struct outside_network* outnet);
/** Free an h1-only entry */
static void doh_h1_only_node_del(rbnode_type* node, void* arg);
/** Log a message about an HTTP/2 DNS-over-HTTPS connection */
static void doh_h2_log(enum verbosity_value v, struct doh_h2_conn* hc,
	const char* msg);
/** Attach the queries that wait for a stream on a pooled HTTP/2
 * connection that has room */
static void doh_h2_start_waiters(struct outside_network* outnet);
/** True if a query for the full pooled HTTP/2 connection opens a new one */
static int doh_h2_full_new_conn(struct doh_h2_conn* hc, int slot);
#endif

int 
pending_cmp(const void* key1, const void* key2)
{
	struct pending *p1 = (struct pending*)key1;
	struct pending *p2 = (struct pending*)key2;
	if(p1->id < p2->id)
		return -1;
	if(p1->id > p2->id)
		return 1;
	log_assert(p1->id == p2->id);
	return sockaddr_cmp(&p1->addr, p1->addrlen, &p2->addr, p2->addrlen);
}

/** transport of a serviced query, for serviced_cmp: 3 for DNS-over-HTTPS,
 * 2 for DNS-over-TLS, 1 for TCP, 0 for UDP (with TCP fallback) */
static int
serviced_transport(struct serviced_query* sq)
{
	if(sq->https_path)
		return 3;
	if(sq->ssl_upstream)
		return 2;
	if(sq->tcp_upstream)
		return 1;
	return 0;
}

/** compare two strings that may be NULL, NULL sorts first */
static int
str_cmp_null(const char* a, const char* b)
{
	if(!a && !b)
		return 0;
	if(!a)
		return -1;
	if(!b)
		return 1;
	return strcmp(a, b);
}

int 
serviced_cmp(const void* key1, const void* key2)
{
	struct serviced_query* q1 = (struct serviced_query*)key1;
	struct serviced_query* q2 = (struct serviced_query*)key2;
	int r, t1, t2;
	if(q1->qbuflen < q2->qbuflen)
		return -1;
	if(q1->qbuflen > q2->qbuflen)
		return 1;
	log_assert(q1->qbuflen == q2->qbuflen);
	log_assert(q1->qbuflen >= 15 /* 10 header, root, type, class */);
	/* alternate casing of qname is still the same query */
	if((r = memcmp(q1->qbuf, q2->qbuf, 10)) != 0)
		return r;
	if((r = memcmp(q1->qbuf+q1->qbuflen-4, q2->qbuf+q2->qbuflen-4, 4)) != 0)
		return r;
	if(q1->dnssec != q2->dnssec) {
		if(q1->dnssec < q2->dnssec)
			return -1;
		return 1;
	}
	if((r = query_dname_compare(q1->qbuf+10, q2->qbuf+10)) != 0)
		return r;
	if((r = edns_opt_list_compare(q1->opt_list, q2->opt_list)) != 0)
		return r;
	if((r = sockaddr_cmp(&q1->addr, q1->addrlen, &q2->addr,
		q2->addrlen)) != 0)
		return r;
	/* Queries to the same ip:port over a different transport, or with
	 * a different TLS authentication name or DoH path, are different
	 * queries; do not let them share one serviced query. */
	t1 = serviced_transport(q1);
	t2 = serviced_transport(q2);
	if(t1 != t2)
		return (t1 < t2)?-1:1;
	if(t1 >= 2) {
		if((r = str_cmp_null(q1->tls_auth_name, q2->tls_auth_name))
			!= 0)
			return r;
		if((r = str_cmp_null(q1->https_path, q2->https_path)) != 0)
			return r;
	}
	return 0;
}

/** compare if the reuse element has the same address, port and same ssl-is
 * used-for-it characteristic */
static int
reuse_cmp_addrportssl(const void* key1, const void* key2)
{
	struct reuse_tcp* r1 = (struct reuse_tcp*)key1;
	struct reuse_tcp* r2 = (struct reuse_tcp*)key2;
	int r;
	/* compare address and port */
	r = sockaddr_cmp(&r1->addr, r1->addrlen, &r2->addr, r2->addrlen);
	if(r != 0)
		return r;

	/* compare if SSL-enabled */
	if(r1->is_ssl && !r2->is_ssl)
		return 1;
	if(!r1->is_ssl && r2->is_ssl)
		return -1;

	/* compare tls_auth_name if SSL-enabled */
	if(r1->is_ssl) {
		if(r1->tls_auth_name && !r2->tls_auth_name)
			return 1;
		if(!r1->tls_auth_name && r2->tls_auth_name)
			return -1;
		if(r1->tls_auth_name && r2->tls_auth_name) {
			r = strcmp(r1->tls_auth_name, r2->tls_auth_name);
			if(r != 0)
				return r;
		}
	}
	return 0;
}

int
reuse_cmp(const void* key1, const void* key2)
{
	int r;
	r = reuse_cmp_addrportssl(key1, key2);
	if(r != 0)
		return r;

	/* compare ptr value */
	if(key1 < key2) return -1;
	if(key1 > key2) return 1;
	return 0;
}

int reuse_id_cmp(const void* key1, const void* key2)
{
	struct waiting_tcp* w1 = (struct waiting_tcp*)key1;
	struct waiting_tcp* w2 = (struct waiting_tcp*)key2;
	if(w1->id < w2->id)
		return -1;
	if(w1->id > w2->id)
		return 1;
	return 0;
}

/** delete waiting_tcp entry. Does not unlink from waiting list. 
 * @param w: to delete.
 */
static void
waiting_tcp_delete(struct waiting_tcp* w)
{
	if(!w) return;
	free(w->tls_auth_name);
	if(w->timer)
		comm_timer_delete(w->timer);
	free(w);
}

/**
 * Pick random outgoing-interface of that family, and bind it.
 * port set to 0 so OS picks a port number for us.
 * if it is the ANY address, do not bind.
 * @param outnet: outside network with the outgoing interfaces.
 * @param addr: destination address.
 * @param addrlen: length of addr.
 * @param s: socket fd.
 * @param pick: returns the chosen interface.
 * @return false on error, socket closed.
 */
static int
outnet_bind_outgoing_tcp(struct outside_network* outnet,
	struct sockaddr_storage* addr, socklen_t addrlen, int s,
	struct port_if** pick)
{
	struct port_if* pi = NULL;
	int num;
	*pick = NULL;
#ifdef INET6
	if(addr_is_ip6(addr, addrlen))
		num = outnet->num_ip6;
	else
#endif
		num = outnet->num_ip4;
	if(num == 0) {
		log_err("no TCP outgoing interfaces of family");
		log_addr(VERB_OPS, "for addr", addr, addrlen);
		sock_close(s);
		return 0;
	}
#ifdef INET6
	if(addr_is_ip6(addr, addrlen))
		pi = &outnet->ip6_ifs[ub_random_max(outnet->rnd, num)];
	else
#endif
		pi = &outnet->ip4_ifs[ub_random_max(outnet->rnd, num)];
	log_assert(pi);
	*pick = pi;
	if(addr_is_any(&pi->addr, pi->addrlen)) {
		/* binding to the ANY interface is for listening sockets */
		return 1;
	}
	/* set port to 0 */
	if(addr_is_ip6(&pi->addr, pi->addrlen))
		((struct sockaddr_in6*)&pi->addr)->sin6_port = 0;
	else	((struct sockaddr_in*)&pi->addr)->sin_port = 0;
	if(bind(s, (struct sockaddr*)&pi->addr, pi->addrlen) != 0) {
#ifndef USE_WINSOCK
#ifdef EADDRNOTAVAIL
		if(!(verbosity < 4 && errno == EADDRNOTAVAIL))
#endif
#else /* USE_WINSOCK */
		if(!(verbosity < 4 && WSAGetLastError() == WSAEADDRNOTAVAIL))
#endif
		    log_err("outgoing tcp: bind: %s", sock_strerror(errno));
		sock_close(s);
		return 0;
	}
	log_addr(VERB_ALGO, "tcp bound to src", &pi->addr, pi->addrlen);
	return 1;
}

/**
 * Pick random outgoing-interface of that family, and bind it.
 * @param pend: pending tcp structure, for storing the local address choice.
 * @param w: tcp structure with destination address.
 * @param s: socket fd.
 * @return false on error, socket closed.
 */
static int
pick_outgoing_tcp(struct pending_tcp* pend, struct waiting_tcp* w, int s)
{
	return outnet_bind_outgoing_tcp(w->outnet, &w->addr, w->addrlen, s,
		&pend->pi);
}

/** get TCP file descriptor for address, returns -1 on failure,
 * tcp_mss is 0 or maxseg size to set for TCP packets. */
int
outnet_get_tcp_fd(struct sockaddr_storage* addr, socklen_t addrlen,
	int tcp_mss, int dscp, int nodelay)
{
	int s;
	int af;
	char* err;
#if defined(SO_REUSEADDR) || defined(IP_BIND_ADDRESS_NO_PORT)	\
	|| defined(TCP_NODELAY)
	int on = 1;
#endif
#ifdef INET6
	if(addr_is_ip6(addr, addrlen)){
		s = socket(PF_INET6, SOCK_STREAM, IPPROTO_TCP);
		af = AF_INET6;
	} else {
#else
	{
#endif
		af = AF_INET;
		s = socket(PF_INET, SOCK_STREAM, IPPROTO_TCP);
	}
	if(s == -1) {
		log_err_addr("outgoing tcp: socket", sock_strerror(errno),
			addr, addrlen);
		return -1;
	}

#ifdef SO_REUSEADDR
	if(setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (void*)&on,
		(socklen_t)sizeof(on)) < 0) {
		verbose(VERB_ALGO, "outgoing tcp:"
			" setsockopt(.. SO_REUSEADDR ..) failed");
	}
#endif

	err = set_ip_dscp(s, af, dscp);
	if(err != NULL) {
		verbose(VERB_ALGO, "outgoing tcp:"
			"error setting IP DiffServ codepoint on socket");
	}

	if(tcp_mss > 0) {
#if defined(IPPROTO_TCP) && defined(TCP_MAXSEG)
		if(setsockopt(s, IPPROTO_TCP, TCP_MAXSEG,
			(void*)&tcp_mss, (socklen_t)sizeof(tcp_mss)) < 0) {
			verbose(VERB_ALGO, "outgoing tcp:"
				" setsockopt(.. TCP_MAXSEG ..) failed");
		}
#else
		verbose(VERB_ALGO, "outgoing tcp:"
			" setsockopt(TCP_MAXSEG) unsupported");
#endif /* defined(IPPROTO_TCP) && defined(TCP_MAXSEG) */
	}
#ifdef IP_BIND_ADDRESS_NO_PORT
	if(setsockopt(s, IPPROTO_IP, IP_BIND_ADDRESS_NO_PORT, (void*)&on,
		(socklen_t)sizeof(on)) < 0) {
		verbose(VERB_ALGO, "outgoing tcp:"
			" setsockopt(.. IP_BIND_ADDRESS_NO_PORT ..) failed");
	}
#endif /* IP_BIND_ADDRESS_NO_PORT */
	if(nodelay) {
#if defined(IPPROTO_TCP) && defined(TCP_NODELAY)
		if(setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (void*)&on,
			(socklen_t)sizeof(on)) < 0) {
			verbose(VERB_ALGO, "outgoing tcp:"
				" setsockopt(.. TCP_NODELAY ..) failed");
		}
#else
		verbose(VERB_ALGO, "outgoing tcp:"
			" setsockopt(.. TCP_NODELAY ..) unsupported");
#endif /* defined(IPPROTO_TCP) && defined(TCP_NODELAY) */
	}
	return s;
}

/** connect tcp connection to addr, 0 on failure */
int
outnet_tcp_connect(int s, struct sockaddr_storage* addr, socklen_t addrlen)
{
	if(connect(s, (struct sockaddr*)addr, addrlen) == -1) {
#ifndef USE_WINSOCK
#ifdef EINPROGRESS
		if(errno != EINPROGRESS) {
#endif
			if(tcp_connect_errno_needs_log(
				(struct sockaddr*)addr, addrlen))
				log_err_addr("outgoing tcp: connect",
					strerror(errno), addr, addrlen);
			close(s);
			return 0;
#ifdef EINPROGRESS
		}
#endif
#else /* USE_WINSOCK */
		if(WSAGetLastError() != WSAEINPROGRESS &&
			WSAGetLastError() != WSAEWOULDBLOCK) {
			closesocket(s);
			return 0;
		}
#endif
	}
	return 1;
}

/** log reuse item addr and ptr with message */
static void
log_reuse_tcp(enum verbosity_value v, const char* msg, struct reuse_tcp* reuse)
{
	uint16_t port;
	char addrbuf[128];
	if(verbosity < v) return;
	if(!reuse || !reuse->pending || !reuse->pending->c)
		return;
	addr_to_str(&reuse->addr, reuse->addrlen, addrbuf, sizeof(addrbuf));
	port = ntohs(((struct sockaddr_in*)&reuse->addr)->sin_port);
	verbose(v, "%s %s#%u fd %d", msg, addrbuf, (unsigned)port,
		reuse->pending->c->fd);
}

/** pop the first element from the writewait list */
struct waiting_tcp*
reuse_write_wait_pop(struct reuse_tcp* reuse)
{
	struct waiting_tcp* w = reuse->write_wait_first;
	if(!w)
		return NULL;
	log_assert(w->write_wait_queued);
	log_assert(!w->write_wait_prev);
	reuse->write_wait_first = w->write_wait_next;
	if(w->write_wait_next)
		w->write_wait_next->write_wait_prev = NULL;
	else	reuse->write_wait_last = NULL;
	w->write_wait_queued = 0;
	w->write_wait_next = NULL;
	w->write_wait_prev = NULL;
	return w;
}

/** remove the element from the writewait list */
void
reuse_write_wait_remove(struct reuse_tcp* reuse, struct waiting_tcp* w)
{
	log_assert(w);
	log_assert(w->write_wait_queued);
	if(!w)
		return;
	if(!w->write_wait_queued)
		return;
	if(w->write_wait_prev)
		w->write_wait_prev->write_wait_next = w->write_wait_next;
	else	reuse->write_wait_first = w->write_wait_next;
	log_assert(!w->write_wait_prev ||
		w->write_wait_prev->write_wait_next != w->write_wait_prev);
	if(w->write_wait_next)
		w->write_wait_next->write_wait_prev = w->write_wait_prev;
	else	reuse->write_wait_last = w->write_wait_prev;
	log_assert(!w->write_wait_next
		|| w->write_wait_next->write_wait_prev != w->write_wait_next);
	w->write_wait_queued = 0;
	w->write_wait_next = NULL;
	w->write_wait_prev = NULL;
}

/** push the element after the last on the writewait list */
void
reuse_write_wait_push_back(struct reuse_tcp* reuse, struct waiting_tcp* w)
{
	if(!w) return;
	log_assert(!w->write_wait_queued);
	if(reuse->write_wait_last) {
		reuse->write_wait_last->write_wait_next = w;
		log_assert(reuse->write_wait_last->write_wait_next !=
			reuse->write_wait_last);
		w->write_wait_prev = reuse->write_wait_last;
	} else {
		reuse->write_wait_first = w;
		w->write_wait_prev = NULL;
	}
	w->write_wait_next = NULL;
	reuse->write_wait_last = w;
	w->write_wait_queued = 1;
}

/** insert element in tree by id */
void
reuse_tree_by_id_insert(struct reuse_tcp* reuse, struct waiting_tcp* w)
{
#ifdef UNBOUND_DEBUG
	rbnode_type* added;
#endif
	log_assert(w->id_node.key == NULL);
	w->id_node.key = w;
#ifdef UNBOUND_DEBUG
	added =
#else
	(void)
#endif
	rbtree_insert(&reuse->tree_by_id, &w->id_node);
	log_assert(added);  /* should have been added */
}

/** find element in tree by id */
struct waiting_tcp*
reuse_tcp_by_id_find(struct reuse_tcp* reuse, uint16_t id)
{
	struct waiting_tcp key_w;
	rbnode_type* n;
	memset(&key_w, 0, sizeof(key_w));
	key_w.id_node.key = &key_w;
	key_w.id = id;
	n = rbtree_search(&reuse->tree_by_id, &key_w);
	if(!n) return NULL;
	return (struct waiting_tcp*)n->key;
}

/** return ID value of rbnode in tree_by_id */
static uint16_t
tree_by_id_get_id(rbnode_type* node)
{
	struct waiting_tcp* w = (struct waiting_tcp*)node->key;
	return w->id;
}

/** insert into reuse tcp tree and LRU, false on failure (duplicate) */
int
reuse_tcp_insert(struct outside_network* outnet, struct pending_tcp* pend_tcp)
{
	log_reuse_tcp(VERB_CLIENT, "reuse_tcp_insert", &pend_tcp->reuse);
	if(pend_tcp->reuse.item_on_lru_list) {
		if(!pend_tcp->reuse.node.key)
			log_err("internal error: reuse_tcp_insert: "
				"in lru list without key");
		return 1;
	}
	pend_tcp->reuse.node.key = &pend_tcp->reuse;
	pend_tcp->reuse.pending = pend_tcp;
	if(!rbtree_insert(&outnet->tcp_reuse, &pend_tcp->reuse.node)) {
		/* We are not in the LRU list but we are already in the
		 * tcp_reuse tree, strange.
		 * Continue to add ourselves to the LRU list. */
		log_err("internal error: reuse_tcp_insert: in lru list but "
			"not in the tree");
	}
	/* insert into LRU, first is newest */
	pend_tcp->reuse.lru_prev = NULL;
	if(outnet->tcp_reuse_first) {
		pend_tcp->reuse.lru_next = outnet->tcp_reuse_first;
		log_assert(pend_tcp->reuse.lru_next != &pend_tcp->reuse);
		outnet->tcp_reuse_first->lru_prev = &pend_tcp->reuse;
		log_assert(outnet->tcp_reuse_first->lru_prev !=
			outnet->tcp_reuse_first);
	} else {
		pend_tcp->reuse.lru_next = NULL;
		outnet->tcp_reuse_last = &pend_tcp->reuse;
	}
	outnet->tcp_reuse_first = &pend_tcp->reuse;
	pend_tcp->reuse.item_on_lru_list = 1;
	log_assert((!outnet->tcp_reuse_first && !outnet->tcp_reuse_last) ||
		(outnet->tcp_reuse_first && outnet->tcp_reuse_last));
	log_assert(outnet->tcp_reuse_first != outnet->tcp_reuse_first->lru_next &&
		outnet->tcp_reuse_first != outnet->tcp_reuse_first->lru_prev);
	log_assert(outnet->tcp_reuse_last != outnet->tcp_reuse_last->lru_next &&
		outnet->tcp_reuse_last != outnet->tcp_reuse_last->lru_prev);
	return 1;
}

/** find reuse tcp stream to destination for query, or NULL if none */
static struct reuse_tcp*
reuse_tcp_find(struct outside_network* outnet, struct sockaddr_storage* addr,
	socklen_t addrlen, int use_ssl, char* tls_auth_name)
{
	struct waiting_tcp key_w;
	struct pending_tcp key_p;
	struct comm_point c;
	rbnode_type* result = NULL, *prev;
	verbose(VERB_CLIENT, "reuse_tcp_find");
	memset(&key_w, 0, sizeof(key_w));
	memset(&key_p, 0, sizeof(key_p));
	memset(&c, 0, sizeof(c));
	key_p.query = &key_w;
	key_p.c = &c;
	key_p.reuse.pending = &key_p;
	key_p.reuse.node.key = &key_p.reuse;
	if(use_ssl) {
		key_p.reuse.is_ssl = 1;
		key_p.reuse.tls_auth_name = tls_auth_name;
	}
	if(addrlen > (socklen_t)sizeof(key_p.reuse.addr))
		return NULL;
	memmove(&key_p.reuse.addr, addr, addrlen);
	key_p.reuse.addrlen = addrlen;

	verbose(VERB_CLIENT, "reuse_tcp_find: num reuse streams %u",
		(unsigned)outnet->tcp_reuse.count);
	if(outnet->tcp_reuse.root == NULL ||
		outnet->tcp_reuse.root == RBTREE_NULL)
		return NULL;
	if(rbtree_find_less_equal(&outnet->tcp_reuse, &key_p.reuse,
		&result)) {
		/* exact match */
		/* but the key is on stack, and ptr is compared, impossible */
		log_assert(&key_p.reuse != (struct reuse_tcp*)result);
		log_assert(&key_p != ((struct reuse_tcp*)result)->pending);
	}

	/* It is possible that we search for something before the first element
	 * in the tree. Replace a null pointer with the first element.
	 */
	if (!result) {
		verbose(VERB_CLIENT, "reuse_tcp_find: taking first");
		result = rbtree_first(&outnet->tcp_reuse);
	}

	/* not found, return null */
	if(!result || result == RBTREE_NULL)
		return NULL;

	/* It is possible that we got the previous address, but that the
	 * address we are looking for is in the tree. If the address we got
	 * is less than the address we are looking, then take the next entry.
	 */
	if (reuse_cmp_addrportssl(result->key, &key_p.reuse) < 0) {
		verbose(VERB_CLIENT, "reuse_tcp_find: key too low");
		result = rbtree_next(result);
	}

	verbose(VERB_CLIENT, "reuse_tcp_find check inexact match");
	/* inexact match, find one of possibly several connections to the
	 * same destination address, with the correct port, ssl, and
	 * also less than max number of open queries, or else, fail to open
	 * a new one */
	/* rewind to start of sequence of same address,port,ssl */
	prev = rbtree_previous(result);
	while(prev && prev != RBTREE_NULL &&
		reuse_cmp_addrportssl(prev->key, &key_p.reuse) == 0) {
		result = prev;
		prev = rbtree_previous(result);
	}

	/* loop to find first one that has correct characteristics */
	while(result && result != RBTREE_NULL &&
		reuse_cmp_addrportssl(result->key, &key_p.reuse) == 0) {
		if(((struct reuse_tcp*)result)->tree_by_id.count <
			outnet->max_reuse_tcp_queries) {
			/* same address, port, ssl-yes-or-no, and has
			 * space for another query */
			return (struct reuse_tcp*)result;
		}
		result = rbtree_next(result);
	}
	return NULL;
}

/** use the buffer to setup writing the query */
static void
outnet_tcp_take_query_setup(int s, struct pending_tcp* pend,
	struct waiting_tcp* w)
{
	struct timeval tv;
	verbose(VERB_CLIENT, "outnet_tcp_take_query_setup: setup packet to write "
		"len %d timeout %d msec",
		(int)w->pkt_len, w->timeout);
	pend->c->tcp_write_pkt = w->pkt;
	pend->c->tcp_write_pkt_len = w->pkt_len;
	pend->c->tcp_write_and_read = 1;
	pend->c->tcp_write_byte_count = 0;
	pend->c->tcp_is_reading = 0;
	comm_point_start_listening(pend->c, s, -1);
	/* set timer on the waiting_tcp entry, this is the write timeout
	 * for the written packet.  The timer on pend->c is the timer
	 * for when there is no written packet and we have readtimeouts */
#ifndef S_SPLINT_S
	tv.tv_sec = w->timeout/1000;
	tv.tv_usec = (w->timeout%1000)*1000;
#endif
	/* if the waiting_tcp was previously waiting for a buffer in the
	 * outside_network.tcpwaitlist, then the timer is reset now that
	 * we start writing it */
	comm_timer_set(w->timer, &tv);
}

/** use next free buffer to service a tcp query */
static int
outnet_tcp_take_into_use(struct waiting_tcp* w)
{
	struct pending_tcp* pend = w->outnet->tcp_free;
	char* tls_auth_name = NULL;
	int s;
	log_assert(pend);
	log_assert(w->pkt);
	log_assert(w->pkt_len > 0);
	log_assert(w->addrlen > 0);
	pend->c->tcp_do_toggle_rw = 0;
	pend->c->tcp_do_close = 0;

	/* Consistency check, if we have ssl_upstream but no sslctx, then
	 * log an error and return failure.
	 */
	if (w->ssl_upstream && !w->outnet->sslctx) {
		log_err("SSL upstream requested but no SSL context");
		return 0;
	}

	/* open socket */
	s = outnet_get_tcp_fd(&w->addr, w->addrlen, w->outnet->tcp_mss,
		w->outnet->ip_dscp, w->ssl_upstream);

	if(s == -1)
		return 0;

	if(!pick_outgoing_tcp(pend, w, s))
		return 0;

	fd_set_nonblock(s);
#ifdef USE_OSX_MSG_FASTOPEN
	/* API for fast open is different here. We use a connectx() function and 
	   then writes can happen as normal even using SSL.*/
	/* connectx requires that the len be set in the sockaddr struct*/
	struct sockaddr_in *addr_in = (struct sockaddr_in *)&w->addr;
	addr_in->sin_len = w->addrlen;
	sa_endpoints_t endpoints;
	endpoints.sae_srcif = 0;
	endpoints.sae_srcaddr = NULL;
	endpoints.sae_srcaddrlen = 0;
	endpoints.sae_dstaddr = (struct sockaddr *)&w->addr;
	endpoints.sae_dstaddrlen = w->addrlen;
	if (connectx(s, &endpoints, SAE_ASSOCID_ANY,  
	             CONNECT_DATA_IDEMPOTENT | CONNECT_RESUME_ON_READ_WRITE,
	             NULL, 0, NULL, NULL) == -1) {
		/* if fails, failover to connect for OSX 10.10 */
#ifdef EINPROGRESS
		if(errno != EINPROGRESS) {
#else
		if(1) {
#endif
			if(connect(s, (struct sockaddr*)&w->addr, w->addrlen) == -1) {
#else /* USE_OSX_MSG_FASTOPEN*/
#ifdef USE_MSG_FASTOPEN
	pend->c->tcp_do_fastopen = 1;
	/* Only do TFO for TCP in which case no connect() is required here.
	   Don't combine client TFO with SSL, since OpenSSL can't 
	   currently support doing a handshake on fd that already isn't connected*/
	if (w->outnet->sslctx && w->ssl_upstream) {
		if(connect(s, (struct sockaddr*)&w->addr, w->addrlen) == -1) {
#else /* USE_MSG_FASTOPEN*/
	if(connect(s, (struct sockaddr*)&w->addr, w->addrlen) == -1) {
#endif /* USE_MSG_FASTOPEN*/
#endif /* USE_OSX_MSG_FASTOPEN*/
#ifndef USE_WINSOCK
#ifdef EINPROGRESS
		if(errno != EINPROGRESS) {
#else
		if(1) {
#endif
			if(tcp_connect_errno_needs_log(
				(struct sockaddr*)&w->addr, w->addrlen))
				log_err_addr("outgoing tcp: connect",
					strerror(errno), &w->addr, w->addrlen);
			close(s);
#else /* USE_WINSOCK */
		if(WSAGetLastError() != WSAEINPROGRESS &&
			WSAGetLastError() != WSAEWOULDBLOCK) {
			closesocket(s);
#endif
			return 0;
		}
	}
#ifdef USE_MSG_FASTOPEN
	}
#endif /* USE_MSG_FASTOPEN */
#ifdef USE_OSX_MSG_FASTOPEN
		}
	}
#endif /* USE_OSX_MSG_FASTOPEN */
	if(w->outnet->sslctx && w->ssl_upstream) {
		pend->c->ssl = outgoing_ssl_fd(w->outnet->sslctx, s);
		if(!pend->c->ssl) {
			pend->c->fd = s;
			comm_point_close(pend->c);
			return 0;
		}
		verbose(VERB_ALGO, "the query is using TLS encryption, for %s",
			(w->tls_auth_name?w->tls_auth_name:"an unauthenticated connection"));
#ifdef USE_WINSOCK
		comm_point_tcp_win_bio_cb(pend->c, pend->c->ssl);
#endif
		pend->c->ssl_shake_state = comm_ssl_shake_write;
		if(w->tls_auth_name) {
			/* strdup the auth name, while not linked the list yet,
			 * in case of failure, easy cleanup. */
			tls_auth_name = strdup(w->tls_auth_name);
			if(!tls_auth_name) {
				log_err("out of memory: alloc tls auth name");
				pend->c->fd = s;
#ifdef HAVE_SSL
				SSL_free(pend->c->ssl);
#endif
				pend->c->ssl = NULL;
				comm_point_close(pend->c);
				return 0;
			}
		}
		if(!set_auth_name_on_ssl(pend->c->ssl, tls_auth_name,
			w->outnet->tls_use_sni)) {
			pend->c->fd = s;
#ifdef HAVE_SSL
			SSL_free(pend->c->ssl);
#endif
			pend->c->ssl = NULL;
			comm_point_close(pend->c);
			free(tls_auth_name);
			return 0;
		}
	}
	w->next_waiting = (void*)pend;
	w->outnet->num_tcp_outgoing++;
	w->outnet->tcp_free = pend->next_free;
	pend->next_free = NULL;
	pend->query = w;
	pend->reuse.outnet = w->outnet;
	pend->c->repinfo.remote_addrlen = w->addrlen;
	pend->c->tcp_more_read_again = &pend->reuse.cp_more_read_again;
	pend->c->tcp_more_write_again = &pend->reuse.cp_more_write_again;
	pend->reuse.cp_more_read_again = 0;
	pend->reuse.cp_more_write_again = 0;
	memcpy(&pend->c->repinfo.remote_addr, &w->addr, w->addrlen);
	pend->reuse.pending = pend;

	/* Remove from tree in case the is_ssl will be different and causes the
	 * identity of the reuse_tcp to change; could result in nodes not being
	 * deleted from the tree (because the new identity does not match the
	 * previous node) but their ->key would be changed to NULL. */
	if(pend->reuse.node.key)
		reuse_tcp_remove_tree_list(w->outnet, &pend->reuse);

	if(pend->c->ssl) {
		pend->reuse.is_ssl = 1;
		if(pend->reuse.tls_auth_name)
			free(pend->reuse.tls_auth_name);
		pend->reuse.tls_auth_name = tls_auth_name;
		tls_auth_name = NULL;
	} else {
		pend->reuse.is_ssl = 0;
		if(pend->reuse.tls_auth_name)
			free(pend->reuse.tls_auth_name);
		pend->reuse.tls_auth_name = NULL;
	}
	/* free tls auth name if nonNULL */
	free(tls_auth_name);
	/* insert in reuse by address tree if not already inserted there */
	(void)reuse_tcp_insert(w->outnet, pend);
	reuse_tree_by_id_insert(&pend->reuse, w);
	outnet_tcp_take_query_setup(s, pend, w);
	return 1;
}

/** Touch the lru of a reuse_tcp element, it is in use.
 * This moves it to the front of the list, where it is not likely to
 * be closed.  Items at the back of the list are closed to make space. */
void
reuse_tcp_lru_touch(struct outside_network* outnet, struct reuse_tcp* reuse)
{
	if(!reuse->item_on_lru_list) {
		log_err("internal error: we need to touch the lru_list but item not in list");
		return; /* not on the list, no lru to modify */
	}
	log_assert(reuse->lru_prev ||
		(!reuse->lru_prev && outnet->tcp_reuse_first == reuse));
	if(!reuse->lru_prev)
		return; /* already first in the list */
	/* remove at current position */
	/* since it is not first, there is a previous element */
	reuse->lru_prev->lru_next = reuse->lru_next;
	log_assert(reuse->lru_prev->lru_next != reuse->lru_prev);
	if(reuse->lru_next)
		reuse->lru_next->lru_prev = reuse->lru_prev;
	else	outnet->tcp_reuse_last = reuse->lru_prev;
	log_assert(!reuse->lru_next || reuse->lru_next->lru_prev != reuse->lru_next);
	log_assert(outnet->tcp_reuse_last != outnet->tcp_reuse_last->lru_next &&
		outnet->tcp_reuse_last != outnet->tcp_reuse_last->lru_prev);
	/* insert at the front */
	reuse->lru_prev = NULL;
	reuse->lru_next = outnet->tcp_reuse_first;
	if(outnet->tcp_reuse_first) {
		outnet->tcp_reuse_first->lru_prev = reuse;
	}
	log_assert(reuse->lru_next != reuse);
	/* since it is not first, it is not the only element and
	 * lru_next is thus not NULL and thus reuse is now not the last in
	 * the list, so outnet->tcp_reuse_last does not need to be modified */
	outnet->tcp_reuse_first = reuse;
	log_assert(outnet->tcp_reuse_first != outnet->tcp_reuse_first->lru_next &&
		outnet->tcp_reuse_first != outnet->tcp_reuse_first->lru_prev);
	log_assert((!outnet->tcp_reuse_first && !outnet->tcp_reuse_last) ||
		(outnet->tcp_reuse_first && outnet->tcp_reuse_last));
}

/** Snip the last reuse_tcp element off of the LRU list */
struct reuse_tcp*
reuse_tcp_lru_snip(struct outside_network* outnet)
{
	struct reuse_tcp* reuse = outnet->tcp_reuse_last;
	if(!reuse) return NULL;
	/* snip off of LRU */
	log_assert(reuse->lru_next == NULL);
	if(reuse->lru_prev) {
		outnet->tcp_reuse_last = reuse->lru_prev;
		reuse->lru_prev->lru_next = NULL;
	} else {
		outnet->tcp_reuse_last = NULL;
		outnet->tcp_reuse_first = NULL;
	}
	log_assert((!outnet->tcp_reuse_first && !outnet->tcp_reuse_last) ||
		(outnet->tcp_reuse_first && outnet->tcp_reuse_last));
	reuse->item_on_lru_list = 0;
	reuse->lru_next = NULL;
	reuse->lru_prev = NULL;
	return reuse;
}

/** remove waiting tcp from the outnet waiting list */
void
outnet_waiting_tcp_list_remove(struct outside_network* outnet, struct waiting_tcp* w)
{
	struct waiting_tcp* p = outnet->tcp_wait_first, *prev = NULL;
	w->on_tcp_waiting_list = 0;
	while(p) {
		if(p == w) {
			/* remove w */
			if(prev)
				prev->next_waiting = w->next_waiting;
			else	outnet->tcp_wait_first = w->next_waiting;
			if(outnet->tcp_wait_last == w)
				outnet->tcp_wait_last = prev;
			w->next_waiting = NULL;
			return;
		}
		prev = p;
		p = p->next_waiting;
	}
	/* outnet_waiting_tcp_list_remove is currently called only with items
	 * that are already in the waiting list. */
	log_assert(0);
}

/** pop the first waiting tcp from the outnet waiting list */
struct waiting_tcp*
outnet_waiting_tcp_list_pop(struct outside_network* outnet)
{
	struct waiting_tcp* w = outnet->tcp_wait_first;
	if(!outnet->tcp_wait_first) return NULL;
	log_assert(w->on_tcp_waiting_list);
	outnet->tcp_wait_first = w->next_waiting;
	if(outnet->tcp_wait_last == w)
		outnet->tcp_wait_last = NULL;
	w->on_tcp_waiting_list = 0;
	w->next_waiting = NULL;
	return w;
}

/** add waiting_tcp element to the outnet tcp waiting list */
void
outnet_waiting_tcp_list_add(struct outside_network* outnet,
	struct waiting_tcp* w, int set_timer)
{
	struct timeval tv;
	log_assert(!w->on_tcp_waiting_list);
	if(w->on_tcp_waiting_list)
		return;
	w->next_waiting = NULL;
	if(outnet->tcp_wait_last)
		outnet->tcp_wait_last->next_waiting = w;
	else	outnet->tcp_wait_first = w;
	outnet->tcp_wait_last = w;
	w->on_tcp_waiting_list = 1;
	if(set_timer) {
#ifndef S_SPLINT_S
		tv.tv_sec = w->timeout/1000;
		tv.tv_usec = (w->timeout%1000)*1000;
#endif
		comm_timer_set(w->timer, &tv);
	}
}

/** add waiting_tcp element as first to the outnet tcp waiting list */
void
outnet_waiting_tcp_list_add_first(struct outside_network* outnet,
	struct waiting_tcp* w, int reset_timer)
{
	struct timeval tv;
	log_assert(!w->on_tcp_waiting_list);
	if(w->on_tcp_waiting_list)
		return;
	w->next_waiting = outnet->tcp_wait_first;
	log_assert(w->next_waiting != w);
	if(!outnet->tcp_wait_last)
		outnet->tcp_wait_last = w;
	outnet->tcp_wait_first = w;
	w->on_tcp_waiting_list = 1;
	if(reset_timer) {
#ifndef S_SPLINT_S
		tv.tv_sec = w->timeout/1000;
		tv.tv_usec = (w->timeout%1000)*1000;
#endif
		comm_timer_set(w->timer, &tv);
	}
	log_assert(
		(!outnet->tcp_reuse_first && !outnet->tcp_reuse_last) ||
		(outnet->tcp_reuse_first && outnet->tcp_reuse_last));
}

/** call callback on waiting_tcp, if not NULL */
static void
waiting_tcp_callback(struct waiting_tcp* w, struct comm_point* c, int error,
	struct comm_reply* reply_info)
{
	if(w && w->cb) {
		fptr_ok(fptr_whitelist_pending_tcp(w->cb));
		(void)(*w->cb)(c, w->cb_arg, error, reply_info);
	}
}

/** see if buffers can be used to service TCP queries */
static void
use_free_buffer(struct outside_network* outnet)
{
	struct waiting_tcp* w;
	while(outnet->tcp_wait_first && !outnet->want_to_quit) {
#ifdef USE_DNSTAP
		struct pending_tcp* pend_tcp = NULL;
#endif
		struct reuse_tcp* reuse = NULL;
		w = outnet_waiting_tcp_list_pop(outnet);
		log_assert(
			(!outnet->tcp_reuse_first && !outnet->tcp_reuse_last) ||
			(outnet->tcp_reuse_first && outnet->tcp_reuse_last));
		reuse = reuse_tcp_find(outnet, &w->addr, w->addrlen,
			w->ssl_upstream, w->tls_auth_name);
		/* re-select an ID when moving to a new TCP buffer */
		w->id = tcp_select_id(outnet, reuse);
		LDNS_ID_SET(w->pkt, w->id);
		if(reuse) {
			log_reuse_tcp(VERB_CLIENT, "use free buffer for waiting tcp: "
				"found reuse", reuse);
#ifdef USE_DNSTAP
			pend_tcp = reuse->pending;
#endif
			reuse_tcp_lru_touch(outnet, reuse);
			comm_timer_disable(w->timer);
			w->next_waiting = (void*)reuse->pending;
			reuse_tree_by_id_insert(reuse, w);
			if(reuse->pending->query) {
				/* on the write wait list */
				reuse_write_wait_push_back(reuse, w);
			} else {
				/* write straight away */
				/* stop the timer on read of the fd */
				comm_point_stop_listening(reuse->pending->c);
				reuse->pending->query = w;
				outnet_tcp_take_query_setup(
					reuse->pending->c->fd, reuse->pending,
					w);
			}
		} else if(outnet->tcp_free) {
			struct pending_tcp* pend = w->outnet->tcp_free;
			rbtree_init(&pend->reuse.tree_by_id, reuse_id_cmp);
			pend->reuse.pending = pend;
			memcpy(&pend->reuse.addr, &w->addr, w->addrlen);
			pend->reuse.addrlen = w->addrlen;
			if(!outnet_tcp_take_into_use(w)) {
				waiting_tcp_callback(w, NULL, NETEVENT_CLOSED,
					NULL);
				waiting_tcp_delete(w);
#ifdef USE_DNSTAP
				w = NULL;
#endif
			}
#ifdef USE_DNSTAP
			pend_tcp = pend;
#endif
		} else {
			/* no reuse and no free buffer, put back at the start */
			outnet_waiting_tcp_list_add_first(outnet, w, 0);
			break;
		}
#ifdef USE_DNSTAP
		if(outnet->dtenv && pend_tcp && w && w->sq &&
			(outnet->dtenv->log_resolver_query_messages ||
			outnet->dtenv->log_forwarder_query_messages)) {
			sldns_buffer tmp;
			sldns_buffer_init_frm_data(&tmp, w->pkt, w->pkt_len);
			dt_msg_send_outside_query(outnet->dtenv, &w->sq->addr,
				&pend_tcp->pi->addr, comm_tcp, NULL, w->sq->zone,
				w->sq->zonelen, &tmp);
		}
#endif
	}
}

/** delete element from tree by id */
static void
reuse_tree_by_id_delete(struct reuse_tcp* reuse, struct waiting_tcp* w)
{
#ifdef UNBOUND_DEBUG
	rbnode_type* rem;
#endif
	log_assert(w->id_node.key != NULL);
#ifdef UNBOUND_DEBUG
	rem =
#else
	(void)
#endif
	rbtree_delete(&reuse->tree_by_id, w);
	log_assert(rem);  /* should have been there */
	w->id_node.key = NULL;
}

/** move writewait list to go for another connection. */
static void
reuse_move_writewait_away(struct outside_network* outnet,
	struct pending_tcp* pend)
{
	/* the writewait list has not been written yet, so if the
	 * stream was closed, they have not actually been failed, only
	 * the queries written.  Other queries can get written to another
	 * stream.  For upstreams that do not support multiple queries
	 * and answers, the stream can get closed, and then the queries
	 * can get written on a new socket */
	struct waiting_tcp* w;
	if(pend->query && pend->query->error_count == 0 &&
		pend->c->tcp_write_pkt == pend->query->pkt &&
		pend->c->tcp_write_pkt_len == pend->query->pkt_len) {
		/* since the current query is not written, it can also
		 * move to a free buffer */
		if(verbosity >= VERB_CLIENT && pend->query->pkt_len > 12+2+2 &&
			LDNS_QDCOUNT(pend->query->pkt) > 0 &&
			dname_valid(pend->query->pkt+12, pend->query->pkt_len-12)) {
			char buf[LDNS_MAX_DOMAINLEN];
			dname_str(pend->query->pkt+12, buf);
			verbose(VERB_CLIENT, "reuse_move_writewait_away current %s %d bytes were written",
				buf, (int)pend->c->tcp_write_byte_count);
		}
		pend->c->tcp_write_pkt = NULL;
		pend->c->tcp_write_pkt_len = 0;
		pend->c->tcp_write_and_read = 0;
		pend->reuse.cp_more_read_again = 0;
		pend->reuse.cp_more_write_again = 0;
		pend->c->tcp_is_reading = 1;
		w = pend->query;
		pend->query = NULL;
		/* increase error count, so that if the next socket fails too
		 * the server selection is run again with this query failed
		 * and it can select a different server (if possible), or
		 * fail the query */
		w->error_count ++;
		reuse_tree_by_id_delete(&pend->reuse, w);
		outnet_waiting_tcp_list_add(outnet, w, 1);
	}
	while((w = reuse_write_wait_pop(&pend->reuse)) != NULL) {
		if(verbosity >= VERB_CLIENT && w->pkt_len > 12+2+2 &&
			LDNS_QDCOUNT(w->pkt) > 0 &&
			dname_valid(w->pkt+12, w->pkt_len-12)) {
			char buf[LDNS_MAX_DOMAINLEN];
			dname_str(w->pkt+12, buf);
			verbose(VERB_CLIENT, "reuse_move_writewait_away item %s", buf);
		}
		reuse_tree_by_id_delete(&pend->reuse, w);
		outnet_waiting_tcp_list_add(outnet, w, 1);
	}
}

/** remove reused element from tree and lru list */
void
reuse_tcp_remove_tree_list(struct outside_network* outnet,
	struct reuse_tcp* reuse)
{
	verbose(VERB_CLIENT, "reuse_tcp_remove_tree_list");
	if(reuse->node.key) {
		/* delete it from reuse tree */
		if(!rbtree_delete(&outnet->tcp_reuse, reuse)) {
			/* should not be possible, it should be there */
			char buf[256];
			addr_to_str(&reuse->addr, reuse->addrlen, buf,
				sizeof(buf));
			log_err("reuse tcp delete: node not present, internal error, %s ssl %d lru %d", buf, reuse->is_ssl, reuse->item_on_lru_list);
		}
		reuse->node.key = NULL;
		/* defend against loops on broken tree by zeroing the
		 * rbnode structure */
		memset(&reuse->node, 0, sizeof(reuse->node));
	}
	/* delete from reuse list */
	if(reuse->item_on_lru_list) {
		if(reuse->lru_prev) {
			/* assert that members of the lru list are waiting
			 * and thus have a pending pointer to the struct */
			log_assert(reuse->lru_prev->pending);
			reuse->lru_prev->lru_next = reuse->lru_next;
			log_assert(reuse->lru_prev->lru_next != reuse->lru_prev);
		} else {
			log_assert(!reuse->lru_next || reuse->lru_next->pending);
			outnet->tcp_reuse_first = reuse->lru_next;
			log_assert(!outnet->tcp_reuse_first ||
				(outnet->tcp_reuse_first !=
				 outnet->tcp_reuse_first->lru_next &&
				 outnet->tcp_reuse_first !=
				 outnet->tcp_reuse_first->lru_prev));
		}
		if(reuse->lru_next) {
			/* assert that members of the lru list are waiting
			 * and thus have a pending pointer to the struct */
			log_assert(reuse->lru_next->pending);
			reuse->lru_next->lru_prev = reuse->lru_prev;
			log_assert(reuse->lru_next->lru_prev != reuse->lru_next);
		} else {
			log_assert(!reuse->lru_prev || reuse->lru_prev->pending);
			outnet->tcp_reuse_last = reuse->lru_prev;
			log_assert(!outnet->tcp_reuse_last ||
				(outnet->tcp_reuse_last !=
				 outnet->tcp_reuse_last->lru_next &&
				 outnet->tcp_reuse_last !=
				 outnet->tcp_reuse_last->lru_prev));
		}
		log_assert((!outnet->tcp_reuse_first && !outnet->tcp_reuse_last) ||
			(outnet->tcp_reuse_first && outnet->tcp_reuse_last));
		reuse->item_on_lru_list = 0;
		reuse->lru_next = NULL;
		reuse->lru_prev = NULL;
	}
	reuse->pending = NULL;
}

/** helper function that deletes an element from the tree of readwait
 * elements in tcp reuse structure */
static void reuse_del_readwait_elem(rbnode_type* node, void* ATTR_UNUSED(arg))
{
	struct waiting_tcp* w = (struct waiting_tcp*)node->key;
	waiting_tcp_delete(w);
}

/** delete readwait waiting_tcp elements, deletes the elements in the list */
void reuse_del_readwait(rbtree_type* tree_by_id)
{
	if(tree_by_id->root == NULL ||
		tree_by_id->root == RBTREE_NULL)
		return;
	traverse_postorder(tree_by_id, &reuse_del_readwait_elem, NULL);
	rbtree_init(tree_by_id, reuse_id_cmp);
}

/** decommission a tcp buffer, closes commpoint and frees waiting_tcp entry */
static void
decommission_pending_tcp(struct outside_network* outnet, 
	struct pending_tcp* pend)
{
	verbose(VERB_CLIENT, "decommission_pending_tcp");
	/* A certain code path can lead here twice for the same pending_tcp
	 * creating a loop in the free pending_tcp list. */
	if(outnet->tcp_free != pend) {
		pend->next_free = outnet->tcp_free;
		outnet->tcp_free = pend;
	}
	if(pend->reuse.node.key) {
		/* needs unlink from the reuse tree to get deleted */
		reuse_tcp_remove_tree_list(outnet, &pend->reuse);
	}
	if(pend->reuse.tls_auth_name) {
		free(pend->reuse.tls_auth_name);
		pend->reuse.tls_auth_name = NULL;
	}
	/* free SSL structure after remove from outnet tcp reuse tree,
	 * because the c->ssl null or not is used for sorting in the tree */
	if(pend->c->ssl) {
#ifdef HAVE_SSL
		SSL_shutdown(pend->c->ssl);
		SSL_free(pend->c->ssl);
		pend->c->ssl = NULL;
#endif
	}
	comm_point_close(pend->c);
	pend->reuse.cp_more_read_again = 0;
	pend->reuse.cp_more_write_again = 0;
	/* unlink the query and writewait list, it is part of the tree
	 * nodes and is deleted */
	pend->query = NULL;
	pend->reuse.write_wait_first = NULL;
	pend->reuse.write_wait_last = NULL;
	reuse_del_readwait(&pend->reuse.tree_by_id);
}

/** perform failure callbacks for waiting queries in reuse read rbtree */
static void reuse_cb_readwait_for_failure(rbtree_type* tree_by_id, int err)
{
	rbnode_type* node;
	if(tree_by_id->root == NULL ||
		tree_by_id->root == RBTREE_NULL)
		return;
	node = rbtree_first(tree_by_id);
	while(node && node != RBTREE_NULL) {
		struct waiting_tcp* w = (struct waiting_tcp*)node->key;
		waiting_tcp_callback(w, NULL, err, NULL);
		node = rbtree_next(node);
	}
}

/** mark the entry for being in the cb_and_decommission stage */
static void mark_for_cb_and_decommission(rbnode_type* node,
	void* ATTR_UNUSED(arg))
{
	struct waiting_tcp* w = (struct waiting_tcp*)node->key;
	/* Mark the waiting_tcp to signal later code (serviced_delete) that
	 * this item is part of the backed up tree_by_id and will be deleted
	 * later. */
	w->in_cb_and_decommission = 1;
	/* Mark the serviced_query for deletion so that later code through
	 * callbacks (iter_clear .. outnet_serviced_query_stop) won't
	 * prematurely delete it. */
	if(w->cb)
		((struct serviced_query*)w->cb_arg)->to_be_deleted = 1;
}

/** perform callbacks for failure and also decommission pending tcp.
 * the callbacks remove references in sq->pending to the waiting_tcp
 * members of the tree_by_id in the pending tcp.  The pending_tcp is
 * removed before the callbacks, so that the callbacks do not modify
 * the pending_tcp due to its reference in the outside_network reuse tree */
static void reuse_cb_and_decommission(struct outside_network* outnet,
	struct pending_tcp* pend, int error)
{
	rbtree_type store;
	store = pend->reuse.tree_by_id;
	pend->query = NULL;
	rbtree_init(&pend->reuse.tree_by_id, reuse_id_cmp);
	pend->reuse.write_wait_first = NULL;
	pend->reuse.write_wait_last = NULL;
	decommission_pending_tcp(outnet, pend);
	if(store.root != NULL && store.root != RBTREE_NULL) {
		traverse_postorder(&store, &mark_for_cb_and_decommission, NULL);
	}
	reuse_cb_readwait_for_failure(&store, error);
	reuse_del_readwait(&store);
}

/** set timeout on tcp fd and setup read event to catch incoming dns msgs */
static void
reuse_tcp_setup_timeout(struct pending_tcp* pend_tcp, int tcp_reuse_timeout)
{
	log_reuse_tcp(VERB_CLIENT, "reuse_tcp_setup_timeout", &pend_tcp->reuse);
	comm_point_start_listening(pend_tcp->c, -1, tcp_reuse_timeout);
}

/** set timeout on tcp fd and setup read event to catch incoming dns msgs */
static void
reuse_tcp_setup_read_and_timeout(struct pending_tcp* pend_tcp, int tcp_reuse_timeout)
{
	log_reuse_tcp(VERB_CLIENT, "reuse_tcp_setup_readtimeout", &pend_tcp->reuse);
	sldns_buffer_clear(pend_tcp->c->buffer);
	pend_tcp->c->tcp_is_reading = 1;
	pend_tcp->c->tcp_byte_count = 0;
	comm_point_stop_listening(pend_tcp->c);
	comm_point_start_listening(pend_tcp->c, -1, tcp_reuse_timeout);
}

int 
outnet_tcp_cb(struct comm_point* c, void* arg, int error,
	struct comm_reply *reply_info)
{
	struct pending_tcp* pend = (struct pending_tcp*)arg;
	struct outside_network* outnet = pend->reuse.outnet;
	struct waiting_tcp* w = NULL;
	log_assert(pend->reuse.item_on_lru_list && pend->reuse.node.key);
	verbose(VERB_ALGO, "outnettcp cb");
	if(error == NETEVENT_TIMEOUT) {
		if(pend->c->tcp_write_and_read) {
			verbose(VERB_QUERY, "outnettcp got tcp timeout "
				"for read, ignored because write underway");
			/* if we are writing, ignore readtimer, wait for write timer
			 * or write is done */
			return 0;
		} else {
			verbose(VERB_QUERY, "outnettcp got tcp timeout %s",
				(pend->reuse.tree_by_id.count?"for reading pkt":
				"for keepalive for reuse"));
		}
		/* must be timeout for reading or keepalive reuse,
		 * close it. */
		reuse_tcp_remove_tree_list(outnet, &pend->reuse);
	} else if(error == NETEVENT_PKT_WRITTEN) {
		/* the packet we want to write has been written. */
		verbose(VERB_ALGO, "outnet tcp pkt was written event");
		log_assert(c == pend->c);
		log_assert(pend->query->pkt == pend->c->tcp_write_pkt);
		log_assert(pend->query->pkt_len == pend->c->tcp_write_pkt_len);
		pend->c->tcp_write_pkt = NULL;
		pend->c->tcp_write_pkt_len = 0;
		/* the pend.query is already in tree_by_id */
		log_assert(pend->query->id_node.key);
		pend->query = NULL;
		/* setup to write next packet or setup read timeout */
		if(pend->reuse.write_wait_first) {
			verbose(VERB_ALGO, "outnet tcp setup next pkt");
			/* we can write it straight away perhaps, set flag
			 * because this callback called after a tcp write
			 * succeeded and likely more buffer space is available
			 * and we can write some more. */
			pend->reuse.cp_more_write_again = 1;
			pend->query = reuse_write_wait_pop(&pend->reuse);
			comm_point_stop_listening(pend->c);
			outnet_tcp_take_query_setup(pend->c->fd, pend,
				pend->query);
		} else {
			verbose(VERB_ALGO, "outnet tcp writes done, wait");
			pend->c->tcp_write_and_read = 0;
			pend->reuse.cp_more_read_again = 0;
			pend->reuse.cp_more_write_again = 0;
			pend->c->tcp_is_reading = 1;
			comm_point_stop_listening(pend->c);
			reuse_tcp_setup_timeout(pend, outnet->tcp_reuse_timeout);
		}
		return 0;
	} else if(error != NETEVENT_NOERROR) {
		verbose(VERB_QUERY, "outnettcp got tcp error %d", error);
		reuse_move_writewait_away(outnet, pend);
		/* pass error below and exit */
	} else {
		/* check ID */
		if(sldns_buffer_limit(c->buffer) < sizeof(uint16_t)) {
			log_addr(VERB_QUERY, 
				"outnettcp: bad ID in reply, too short, from:",
				&pend->reuse.addr, pend->reuse.addrlen);
			error = NETEVENT_CLOSED;
		} else {
			uint16_t id = LDNS_ID_WIRE(sldns_buffer_begin(
				c->buffer));
			/* find the query the reply is for */
			w = reuse_tcp_by_id_find(&pend->reuse, id);
			/* Make sure that the reply we got is at least for a
			 * sent query with the same ID; the waiting_tcp that
			 * gets a reply is assumed to not be waiting to be
			 * sent. */
			if(w && (w->on_tcp_waiting_list || w->write_wait_queued))
				w = NULL;
			/* Make sure that the new reply we have is not the
			 * same as the query that we are writing right now. */
			if(w && pend->query && w->id == pend->query->id) {
				log_addr(VERB_QUERY,
					"outnettcp: ID in reply, not done writing its query, from:",
					&pend->reuse.addr, pend->reuse.addrlen);
				w = NULL;
				error = NETEVENT_CLOSED;
			}
		}
	}
	if(error == NETEVENT_NOERROR && !w) {
		/* no struct waiting found in tree, no reply to call */
		log_addr(VERB_QUERY, "outnettcp: bad ID in reply, from:",
			&pend->reuse.addr, pend->reuse.addrlen);
		error = NETEVENT_CLOSED;
	}
	if(error == NETEVENT_NOERROR) {
		/* add to reuse tree so it can be reused, if not a failure.
		 * This is possible if the state machine wants to make a tcp
		 * query again to the same destination. */
		if(outnet->tcp_reuse.count < outnet->tcp_reuse_max) {
			(void)reuse_tcp_insert(outnet, pend);
		}
	}
	if(w) {
		log_assert(!w->on_tcp_waiting_list);
		log_assert(!w->write_wait_queued);
		reuse_tree_by_id_delete(&pend->reuse, w);
		verbose(VERB_CLIENT, "outnet tcp callback query err %d buflen %d",
			error, (int)sldns_buffer_limit(c->buffer));
		waiting_tcp_callback(w, c, error, reply_info);
		waiting_tcp_delete(w);
	}
	verbose(VERB_CLIENT, "outnet_tcp_cb reuse after cb");
	if(error == NETEVENT_NOERROR && pend->reuse.node.key) {
		verbose(VERB_CLIENT, "outnet_tcp_cb reuse after cb: keep it");
		/* it is in the reuse_tcp tree, with other queries, or
		 * on the empty list. do not decommission it */
		/* if there are more outstanding queries, we could try to
		 * read again, to see if it is on the input,
		 * because this callback called after a successful read
		 * and there could be more bytes to read on the input */
		if(pend->reuse.tree_by_id.count != 0)
			pend->reuse.cp_more_read_again = 1;
		reuse_tcp_setup_read_and_timeout(pend, outnet->tcp_reuse_timeout);
		return 0;
	}
	verbose(VERB_CLIENT, "outnet_tcp_cb reuse after cb: decommission it");
	/* no queries on it, no space to keep it. or timeout or closed due
	 * to error.  Close it */
	reuse_cb_and_decommission(outnet, pend, (error==NETEVENT_TIMEOUT?
		NETEVENT_TIMEOUT:NETEVENT_CLOSED));
	use_free_buffer(outnet);
	return 0;
}

/** lower use count on pc, see if it can be closed */
static void
portcomm_loweruse(struct outside_network* outnet, struct port_comm* pc)
{
	struct port_if* pif;
	pc->num_outstanding--;
	if(pc->num_outstanding > 0) {
		return;
	}
	/* close it and replace in unused list */
	verbose(VERB_ALGO, "close of port %d", pc->number);
	comm_point_close(pc->cp);
	pif = pc->pif;
	log_assert(pif->inuse > 0);
#ifndef DISABLE_EXPLICIT_PORT_RANDOMISATION
	shared_ports_return_port(outnet->shared_ports, pif->shpif, pc->number);
#endif
	pif->inuse--;
	pif->out[pc->index] = pif->out[pif->inuse];
	pif->out[pc->index]->index = pc->index;
	pc->next = outnet->unused_fds;
	outnet->unused_fds = pc;
}

/** try to send waiting UDP queries */
static void
outnet_send_wait_udp(struct outside_network* outnet)
{
	struct pending* pend;
	/* process waiting queries */
	while(outnet->udp_wait_first && outnet->unused_fds
		&& !outnet->want_to_quit) {
		pend = outnet->udp_wait_first;
		outnet->udp_wait_first = pend->next_waiting;
		if(!pend->next_waiting) outnet->udp_wait_last = NULL;
		sldns_buffer_clear(outnet->udp_buff);
		sldns_buffer_write(outnet->udp_buff, pend->pkt, pend->pkt_len);
		sldns_buffer_flip(outnet->udp_buff);
		free(pend->pkt); /* freeing now makes get_mem correct */
		pend->pkt = NULL;
		pend->pkt_len = 0;
		log_assert(!pend->sq->busy);
		pend->sq->busy = 1;
		if(!randomize_and_send_udp(pend, outnet->udp_buff,
			pend->timeout)) {
			/* callback error on pending */
			if(pend->cb) {
				fptr_ok(fptr_whitelist_pending_udp(pend->cb));
				(void)(*pend->cb)(outnet->unused_fds->cp, pend->cb_arg, 
					NETEVENT_CLOSED, NULL);
			}
			pending_delete(outnet, pend);
		} else {
			pend->sq->busy = 0;
		}
	}
}

/** Clear out all pending requests that are on the port. */
static void
clear_pending_from_port(struct outside_network* outnet, struct comm_point* c)
{
	/* Otherwise, the clear the cache action of unwanted_threshold, can
	 * have revealed this communication port. */
	struct pending* p, *np, *list = NULL, *last = NULL;
	/* First, remove the entries from the tree. */
	/* The rbtree rbnode.right is used to build the temporary list here.
	 * Otherwise the list could be malloced. */
	p = (struct pending*)rbtree_first(outnet->pending);
	while((rbnode_type*)p != RBTREE_NULL) {
		np = (struct pending*)rbtree_next((rbnode_type*)p);
		if(p->pc->cp == c) {
			comm_timer_disable(p->timer);
			(void)rbtree_delete(outnet->pending, p->node.key);
			if(last)
				last->node.right = (rbnode_type*)p;
			else	list = p;
			last = p;
			p->node.right = NULL;
		}
		p = np;
	}

	/* The entries are removed from the tree, call their callbacks. */
	p = list;
	while(p) {
		np = (struct pending*)p->node.right;
		p->node.right = RBTREE_NULL;
		/* callback error on pending */
		if(p->cb) {
			fptr_ok(fptr_whitelist_pending_udp(p->cb));
			(void)(*p->cb)(p->pc->cp, p->cb_arg,
				NETEVENT_CLOSED, NULL);
		}
		portcomm_loweruse(outnet, p->pc);
		pending_delete(NULL, p);
		outnet_send_wait_udp(outnet);
		p = np;
	}
}

int 
outnet_udp_cb(struct comm_point* c, void* arg, int error,
	struct comm_reply *reply_info)
{
	struct outside_network* outnet = (struct outside_network*)arg;
	struct pending key;
	struct pending* p;
	verbose(VERB_ALGO, "answer cb");

	if(error != NETEVENT_NOERROR) {
		verbose(VERB_QUERY, "outnetudp got udp error %d", error);
		return 0;
	}
	if(sldns_buffer_limit(c->buffer) < LDNS_HEADER_SIZE) {
		verbose(VERB_QUERY, "outnetudp udp too short");
		return 0;
	}
	log_assert(reply_info);

	/* setup lookup key */
	key.id = (unsigned)LDNS_ID_WIRE(sldns_buffer_begin(c->buffer));
	memcpy(&key.addr, &reply_info->remote_addr, reply_info->remote_addrlen);
	key.addrlen = reply_info->remote_addrlen;
	verbose(VERB_ALGO, "Incoming reply id = %4.4x", key.id);
	log_addr(VERB_ALGO, "Incoming reply addr =", 
		&reply_info->remote_addr, reply_info->remote_addrlen);

	/* find it, see if this thing is a valid query response */
	verbose(VERB_ALGO, "lookup size is %d entries", (int)outnet->pending->count);
	p = (struct pending*)rbtree_search(outnet->pending, &key);
	if(!p) {
		verbose(VERB_QUERY, "received unwanted or unsolicited udp reply dropped.");
		log_buf(VERB_ALGO, "dropped message", c->buffer);
		outnet->unwanted_replies++;
		if(outnet->unwanted_threshold && ++outnet->unwanted_total 
			>= outnet->unwanted_threshold) {
			log_warn("unwanted reply total reached threshold (%u)"
				" you may be under attack."
				" defensive action: clearing the cache",
				(unsigned)outnet->unwanted_threshold);
			fptr_ok(fptr_whitelist_alloc_cleanup(
				outnet->unwanted_action));
			(*outnet->unwanted_action)(outnet->unwanted_param);
			outnet->unwanted_total = 0;
			clear_pending_from_port(outnet, c);
		}
		return 0;
	}

	verbose(VERB_ALGO, "received udp reply.");
	log_buf(VERB_ALGO, "udp message", c->buffer);
	if(p->pc->cp != c) {
		verbose(VERB_QUERY, "received reply id,addr on wrong port. "
			"dropped.");
		outnet->unwanted_replies++;
		if(outnet->unwanted_threshold && ++outnet->unwanted_total 
			>= outnet->unwanted_threshold) {
			log_warn("unwanted reply total reached threshold (%u)"
				" you may be under attack."
				" defensive action: clearing the cache",
				(unsigned)outnet->unwanted_threshold);
			fptr_ok(fptr_whitelist_alloc_cleanup(
				outnet->unwanted_action));
			(*outnet->unwanted_action)(outnet->unwanted_param);
			outnet->unwanted_total = 0;
			clear_pending_from_port(outnet, c);
		}
		return 0;
	}
	comm_timer_disable(p->timer);
	verbose(VERB_ALGO, "outnet handle udp reply");
	/* delete from tree first in case callback creates a retry */
	(void)rbtree_delete(outnet->pending, p->node.key);
	if(p->cb) {
		fptr_ok(fptr_whitelist_pending_udp(p->cb));
		(void)(*p->cb)(p->pc->cp, p->cb_arg, NETEVENT_NOERROR, reply_info);
	}
	portcomm_loweruse(outnet, p->pc);
	pending_delete(NULL, p);
	outnet_send_wait_udp(outnet);
	return 0;
}

/** calculate number of ip4 and ip6 interfaces*/
static void 
calc_num46(char** ifs, int num_ifs, int do_ip4, int do_ip6, 
	int* num_ip4, int* num_ip6)
{
	int i;
	*num_ip4 = 0;
	*num_ip6 = 0;
	if(num_ifs <= 0) {
		if(do_ip4)
			*num_ip4 = 1;
		if(do_ip6)
			*num_ip6 = 1;
		return;
	}
	for(i=0; i<num_ifs; i++)
	{
		if(str_is_ip6(ifs[i])) {
			if(do_ip6)
				(*num_ip6)++;
		} else {
			if(do_ip4)
				(*num_ip4)++;
		}
	}
}

void
pending_udp_timer_delay_cb(void* arg)
{
	struct pending* p = (struct pending*)arg;
	struct outside_network* outnet = p->outnet;
	verbose(VERB_ALGO, "timeout udp with delay");
	portcomm_loweruse(outnet, p->pc);
	pending_delete(outnet, p);
	outnet_send_wait_udp(outnet);
}

void 
pending_udp_timer_cb(void *arg)
{
	struct pending* p = (struct pending*)arg;
	struct outside_network* outnet = p->outnet;
	/* it timed out */
	verbose(VERB_ALGO, "timeout udp");
	if(p->cb) {
		fptr_ok(fptr_whitelist_pending_udp(p->cb));
		(void)(*p->cb)(p->pc->cp, p->cb_arg, NETEVENT_TIMEOUT, NULL);
	}
	/* if delayclose, keep port open for a longer time.
	 * But if the udpwaitlist exists, then we are struggling to
	 * keep up with demand for sockets, so do not wait, but service
	 * the customer (customer service more important than portICMPs) */
	if(outnet->delayclose && !outnet->udp_wait_first) {
		p->cb = NULL;
		p->timer->callback = &pending_udp_timer_delay_cb;
		comm_timer_set(p->timer, &outnet->delay_tv);
		return;
	}
	portcomm_loweruse(outnet, p->pc);
	pending_delete(outnet, p);
	outnet_send_wait_udp(outnet);
}

/** create pending_tcp buffers */
static int
create_pending_tcp(struct outside_network* outnet, size_t bufsize)
{
	size_t i;
	if(outnet->num_tcp == 0)
		return 1; /* no tcp needed, nothing to do */
	if(!(outnet->tcp_conns = (struct pending_tcp **)calloc(
			outnet->num_tcp, sizeof(struct pending_tcp*))))
		return 0;
	for(i=0; i<outnet->num_tcp; i++) {
		if(!(outnet->tcp_conns[i] = (struct pending_tcp*)calloc(1, 
			sizeof(struct pending_tcp))))
			return 0;
		outnet->tcp_conns[i]->next_free = outnet->tcp_free;
		outnet->tcp_free = outnet->tcp_conns[i];
		outnet->tcp_conns[i]->c = comm_point_create_tcp_out(
			outnet->base, bufsize, outnet_tcp_cb, 
			outnet->tcp_conns[i]);
		if(!outnet->tcp_conns[i]->c)
			return 0;
	}
	return 1;
}

/** setup an outgoing interface, ready address */
static int setup_if(struct port_if* pif, const char* addrstr, size_t numfd,
	struct shared_ports* shp)
{
	if(!ipstrtoaddr(addrstr, UNBOUND_DNS_PORT, &pif->addr, &pif->addrlen) &&
	   !netblockstrtoaddr(addrstr, UNBOUND_DNS_PORT,
			      &pif->addr, &pif->addrlen, &pif->pfxlen))
		return 0;
#ifdef INT_MAX
	if(numfd > (size_t)INT_MAX) {
		log_err("num_ports exceeds INT_MAX");
		return 0;
	}
#endif
#ifndef DISABLE_EXPLICIT_PORT_RANDOMISATION
	pif->shpif = shared_ports_find_if(shp, &pif->addr, pif->addrlen,
		pif->pfxlen);
#else
	(void)shp;
#endif
	pif->maxout = (int)numfd;
	pif->inuse = 0;
	pif->out = (struct port_comm**)calloc(numfd, 
		sizeof(struct port_comm*));
	if(!pif->out)
		return 0;
	return 1;
}

struct outside_network* 
outside_network_create(struct comm_base *base, size_t bufsize, 
	size_t num_ports, char** ifs, int num_ifs, int do_ip4, 
	int do_ip6, size_t num_tcp, int dscp, struct infra_cache* infra,
	struct ub_randstate* rnd, int use_caps_for_id,
	size_t unwanted_threshold, int tcp_mss,
	void (*unwanted_action)(void*), void* unwanted_param, int do_udp,
	void* sslctx, int delayclose, int tls_use_sni, struct dt_env* dtenv,
	int udp_connect, int max_reuse_tcp_queries, int tcp_reuse_timeout,
	int tcp_auth_query_timeout, struct shared_ports* shared_ports)
{
	struct outside_network* outnet = (struct outside_network*)
		calloc(1, sizeof(struct outside_network));
	size_t k;
	if(!outnet) {
		log_err("malloc failed");
		return NULL;
	}
	comm_base_timept(base, &outnet->now_secs, &outnet->now_tv);
	outnet->base = base;
	outnet->num_tcp = num_tcp;
	outnet->max_reuse_tcp_queries = max_reuse_tcp_queries;
	outnet->tcp_reuse_timeout= tcp_reuse_timeout;
	outnet->tcp_auth_query_timeout = tcp_auth_query_timeout;
	/* set from the config by the caller, see worker_init */
	outnet->https_upstream_connect_timeout = 1500;
	outnet->https_upstream_idle_timeout = 30000;
	outnet->num_tcp_outgoing = 0;
	outnet->num_udp_outgoing = 0;
	outnet->infra = infra;
	outnet->rnd = rnd;
	outnet->sslctx = sslctx;
	outnet->tls_use_sni = tls_use_sni;
#ifdef USE_DNSTAP
	outnet->dtenv = dtenv;
#else
	(void)dtenv;
#endif
	outnet->svcd_overhead = 0;
	outnet->want_to_quit = 0;
	outnet->unwanted_threshold = unwanted_threshold;
	outnet->unwanted_action = unwanted_action;
	outnet->unwanted_param = unwanted_param;
	outnet->use_caps_for_id = use_caps_for_id;
	outnet->do_udp = do_udp;
	outnet->tcp_mss = tcp_mss;
	outnet->ip_dscp = dscp;
	outnet->shared_ports = shared_ports;
#ifndef S_SPLINT_S
	if(delayclose) {
		outnet->delayclose = 1;
		outnet->delay_tv.tv_sec = delayclose/1000;
		outnet->delay_tv.tv_usec = (delayclose%1000)*1000;
	}
#endif
	if(udp_connect) {
		outnet->udp_connect = 1;
	}
	if(num_ports == 0) {
		log_err("no outgoing ports available");
		outside_network_delete(outnet);
		return NULL;
	}
#ifdef INT_MAX
	if(num_ports > (size_t)INT_MAX) {
		log_err("outgoing num_ports exceeds INT_MAX");
		outside_network_delete(outnet);
		return NULL;
	}
#endif
#ifndef INET6
	do_ip6 = 0;
#endif
	calc_num46(ifs, num_ifs, do_ip4, do_ip6, 
		&outnet->num_ip4, &outnet->num_ip6);
	if(outnet->num_ip4 != 0) {
		if(!(outnet->ip4_ifs = (struct port_if*)calloc(
			(size_t)outnet->num_ip4, sizeof(struct port_if)))) {
			log_err("malloc failed");
			outside_network_delete(outnet);
			return NULL;
		}
	}
	if(outnet->num_ip6 != 0) {
		if(!(outnet->ip6_ifs = (struct port_if*)calloc(
			(size_t)outnet->num_ip6, sizeof(struct port_if)))) {
			log_err("malloc failed");
			outside_network_delete(outnet);
			return NULL;
		}
	}
	if(	!(outnet->udp_buff = sldns_buffer_new(bufsize)) ||
		!(outnet->pending = rbtree_create(pending_cmp)) ||
		!(outnet->serviced = rbtree_create(serviced_cmp)) ||
		!(outnet->doh_start_timer = comm_timer_create(base,
			doh_start_timer_cb, outnet)) ||
		!(outnet->doh_done_timer = comm_timer_create(base,
			doh_done_timer_cb, outnet)) ||
		!(outnet->doh_h2_pool = rbtree_create(doh_h2_key_cmp)) ||
		!(outnet->doh_h1_only = rbtree_create(doh_h2_key_cmp)) ||
		!(outnet->doh_carrier = (struct comm_point*)calloc(1,
			sizeof(struct comm_point))) ||
		!create_pending_tcp(outnet, bufsize)) {
		log_err("malloc failed");
		outside_network_delete(outnet);
		return NULL;
	}
	rbtree_init(&outnet->tcp_reuse, reuse_cmp);
	outnet->tcp_reuse_max = num_tcp;
	/* HTTP/2 DoH answers reach the callbacks in this buffer, as the
	 * HTTP/1.1 ones do in the http comm point's buffer */
	outnet->doh_carrier->fd = -1;
	outnet->doh_carrier->type = comm_tcp;
	outnet->doh_carrier->buffer = outnet->udp_buff;

	/* allocate commpoints */
	for(k=0; k<num_ports; k++) {
		struct port_comm* pc;
		pc = (struct port_comm*)calloc(1, sizeof(*pc));
		if(!pc) {
			log_err("malloc failed");
			outside_network_delete(outnet);
			return NULL;
		}
		pc->cp = comm_point_create_udp(outnet->base, -1, 
			outnet->udp_buff, 0, outnet_udp_cb, outnet, NULL);
		if(!pc->cp) {
			log_err("malloc failed");
			free(pc);
			outside_network_delete(outnet);
			return NULL;
		}
		pc->next = outnet->unused_fds;
		outnet->unused_fds = pc;
	}

	/* allocate interfaces */
	if(num_ifs == 0) {
		if(do_ip4 && !setup_if(&outnet->ip4_ifs[0], "0.0.0.0", 
			num_ports, outnet->shared_ports)) {
			log_err("malloc failed");
			outside_network_delete(outnet);
			return NULL;
		}
		if(do_ip6 && !setup_if(&outnet->ip6_ifs[0], "::", 
			num_ports, outnet->shared_ports)) {
			log_err("malloc failed");
			outside_network_delete(outnet);
			return NULL;
		}
	} else {
		size_t done_4 = 0, done_6 = 0;
		int i;
		for(i=0; i<num_ifs; i++) {
			if(str_is_ip6(ifs[i]) && do_ip6) {
				if(!setup_if(&outnet->ip6_ifs[done_6], ifs[i],
					num_ports, outnet->shared_ports)){
					log_err("malloc failed");
					outside_network_delete(outnet);
					return NULL;
				}
				done_6++;
			}
			if(!str_is_ip6(ifs[i]) && do_ip4) {
				if(!setup_if(&outnet->ip4_ifs[done_4], ifs[i],
					num_ports, outnet->shared_ports)){
					log_err("malloc failed");
					outside_network_delete(outnet);
					return NULL;
				}
				done_4++;
			}
		}
	}
	return outnet;
}

/** helper pending delete */
static void
pending_node_del(rbnode_type* node, void* arg)
{
	struct pending* pend = (struct pending*)node;
	struct outside_network* outnet = (struct outside_network*)arg;
	pending_delete(outnet, pend);
}

/** helper serviced delete */
static void
serviced_node_del(rbnode_type* node, void* ATTR_UNUSED(arg))
{
	struct serviced_query* sq = (struct serviced_query*)node;
	alloc_reg_release(sq->alloc, sq->region);
	if(sq->timer)
		comm_timer_delete(sq->timer);
	free(sq);
}

void 
outside_network_quit_prepare(struct outside_network* outnet)
{
	if(!outnet)
		return;
	/* prevent queued items from being sent */
	outnet->want_to_quit = 1; 
	/* close DNS-over-HTTPS connections and drop waiting DoH queries;
	 * their serviced queries are freed later without serviced_delete */
	doh_pool_delete(outnet);
}

void 
outside_network_delete(struct outside_network* outnet)
{
	if(!outnet)
		return;
	outnet->want_to_quit = 1;
	/* Before the serviced tree is freed: serviced_node_del frees each
	 * sq directly, never through serviced_delete, so a live doh_query
	 * would keep a dangling sq, an open fd and armed timers. */
	doh_pool_delete(outnet);
	if(outnet->doh_start_timer)
		comm_timer_delete(outnet->doh_start_timer);
	if(outnet->doh_done_timer)
		comm_timer_delete(outnet->doh_done_timer);
	/* doh_pool_delete has emptied the trees */
	free(outnet->doh_h2_pool);
	free(outnet->doh_h1_only);
	free(outnet->doh_carrier);
	free(outnet->doh_user_agent);
	/* check every element, since we can be called on malloc error */
	if(outnet->pending) {
		/* free pending elements, but do no unlink from tree. */
		traverse_postorder(outnet->pending, pending_node_del, NULL);
		free(outnet->pending);
	}
	if(outnet->serviced) {
		traverse_postorder(outnet->serviced, serviced_node_del, NULL);
		free(outnet->serviced);
	}
	if(outnet->udp_buff)
		sldns_buffer_free(outnet->udp_buff);
	if(outnet->unused_fds) {
		struct port_comm* p = outnet->unused_fds, *np;
		while(p) {
			np = p->next;
			comm_point_delete(p->cp);
			free(p);
			p = np;
		}
		outnet->unused_fds = NULL;
	}
	if(outnet->ip4_ifs) {
		int i, k;
		for(i=0; i<outnet->num_ip4; i++) {
			for(k=0; k<outnet->ip4_ifs[i].inuse; k++) {
				struct port_comm* pc = outnet->ip4_ifs[i].
					out[k];
				comm_point_delete(pc->cp);
				free(pc);
			}
			free(outnet->ip4_ifs[i].out);
		}
		free(outnet->ip4_ifs);
	}
	if(outnet->ip6_ifs) {
		int i, k;
		for(i=0; i<outnet->num_ip6; i++) {
			for(k=0; k<outnet->ip6_ifs[i].inuse; k++) {
				struct port_comm* pc = outnet->ip6_ifs[i].
					out[k];
				comm_point_delete(pc->cp);
				free(pc);
			}
			free(outnet->ip6_ifs[i].out);
		}
		free(outnet->ip6_ifs);
	}
	if(outnet->tcp_conns) {
		size_t i;
		for(i=0; i<outnet->num_tcp; i++)
			if(outnet->tcp_conns[i]) {
				struct pending_tcp* pend;
				pend = outnet->tcp_conns[i];
				if(pend->reuse.item_on_lru_list) {
					/* delete waiting_tcp elements that
					 * the tcp conn is working on */
					decommission_pending_tcp(outnet, pend);
				}
				if(pend->reuse.tls_auth_name) {
					free(pend->reuse.tls_auth_name);
					pend->reuse.tls_auth_name = NULL;
				}
				comm_point_delete(outnet->tcp_conns[i]->c);
				free(outnet->tcp_conns[i]);
				outnet->tcp_conns[i] = NULL;
			}
		free(outnet->tcp_conns);
		outnet->tcp_conns = NULL;
	}
	if(outnet->tcp_wait_first) {
		struct waiting_tcp* p = outnet->tcp_wait_first, *np;
		while(p) {
			np = p->next_waiting;
			waiting_tcp_delete(p);
			p = np;
		}
	}
	/* was allocated in struct pending that was deleted above */
	rbtree_init(&outnet->tcp_reuse, reuse_cmp);
	outnet->tcp_reuse_first = NULL;
	outnet->tcp_reuse_last = NULL;
	if(outnet->udp_wait_first) {
		struct pending* p = outnet->udp_wait_first, *np;
		while(p) {
			np = p->next_waiting;
			pending_delete(NULL, p);
			p = np;
		}
	}
	free(outnet);
}

void 
pending_delete(struct outside_network* outnet, struct pending* p)
{
	if(!p)
		return;
	if(outnet && outnet->udp_wait_first &&
		(p->next_waiting || p == outnet->udp_wait_last) ) {
		/* delete from waiting list, if it is in the waiting list */
		struct pending* prev = NULL, *x = outnet->udp_wait_first;
		while(x && x != p) {
			prev = x;
			x = x->next_waiting;
		}
		if(x) {
			log_assert(x == p);
			if(prev)
				prev->next_waiting = p->next_waiting;
			else	outnet->udp_wait_first = p->next_waiting;
			if(outnet->udp_wait_last == p)
				outnet->udp_wait_last = prev;
		}
	}
	if(outnet) {
		(void)rbtree_delete(outnet->pending, p->node.key);
	}
	if(p->timer)
		comm_timer_delete(p->timer);
	free(p->pkt);
	free(p);
}

static void
sai6_putrandom(struct sockaddr_in6 *sa, int pfxlen, struct ub_randstate *rnd)
{
	int i, last;
	if(!(pfxlen > 0 && pfxlen < 128))
		return;
	for(i = 0; i < (128 - pfxlen) / 8; i++) {
		sa->sin6_addr.s6_addr[15-i] = (uint8_t)ub_random_max(rnd, 256);
	}
	last = pfxlen & 7;
	if(last != 0) {
		sa->sin6_addr.s6_addr[15-i] |=
			((0xFF >> last) & ub_random_max(rnd, 256));
	}
}

/**
 * Try to open a UDP socket for outgoing communication.
 * Sets sockets options as needed.
 * @param addr: socket address.
 * @param addrlen: length of address.
 * @param pfxlen: length of network prefix (for address randomisation).
 * @param port: port override for addr.
 * @param inuse: if -1 is returned, this bool means the port was in use.
 * @param rnd: random state (for address randomisation).
 * @param dscp: DSCP to use.
 * @return fd or -1
 */
static int
udp_sockport(struct sockaddr_storage* addr, socklen_t addrlen, int pfxlen,
	int port, int* inuse, struct ub_randstate* rnd, int dscp)
{
	int fd, noproto;
	if(addr_is_ip6(addr, addrlen)) {
		int freebind = 0;
		struct sockaddr_in6 sa = *(struct sockaddr_in6*)addr;
		sa.sin6_port = (in_port_t)htons((uint16_t)port);
		sa.sin6_flowinfo = 0;
		sa.sin6_scope_id = 0;
		if(pfxlen != 0) {
			freebind = 1;
			sai6_putrandom(&sa, pfxlen, rnd);
		}
		fd = create_udp_sock(AF_INET6, SOCK_DGRAM, 
			(struct sockaddr*)&sa, addrlen, 1, inuse, &noproto,
			0, 0, 0, NULL, 0, freebind, 0, dscp);
	} else {
		struct sockaddr_in* sa = (struct sockaddr_in*)addr;
		sa->sin_port = (in_port_t)htons((uint16_t)port);
		fd = create_udp_sock(AF_INET, SOCK_DGRAM, 
			(struct sockaddr*)addr, addrlen, 1, inuse, &noproto,
			0, 0, 0, NULL, 0, 0, 0, dscp);
	}
	return fd;
}

/** Select random ID */
static int
select_id(struct outside_network* outnet, struct pending* pend,
	sldns_buffer* packet)
{
	int id_tries = 0;
	pend->id = GET_RANDOM_ID(outnet->rnd);
	LDNS_ID_SET(sldns_buffer_begin(packet), pend->id);

	/* insert in tree */
	pend->node.key = pend;
	while(!rbtree_insert(outnet->pending, &pend->node)) {
		/* change ID to avoid collision */
		pend->id = GET_RANDOM_ID(outnet->rnd);
		LDNS_ID_SET(sldns_buffer_begin(packet), pend->id);
		id_tries++;
		if(id_tries == MAX_ID_RETRY) {
			pend->id=99999; /* non existent ID */
			log_err("failed to generate unique ID, drop msg");
			return 0;
		}
	}
	verbose(VERB_ALGO, "inserted new pending reply id=%4.4x", pend->id);
	return 1;
}

/** return true is UDP connect error needs to be logged */
static int udp_connect_needs_log(int err, struct sockaddr_storage* addr,
	socklen_t addrlen)
{
	switch(err) {
	case ECONNREFUSED:
#  ifdef ENETUNREACH
	case ENETUNREACH:
#  endif
#  ifdef EHOSTDOWN
	case EHOSTDOWN:
#  endif
#  ifdef EHOSTUNREACH
	case EHOSTUNREACH:
#  endif
#  ifdef ENETDOWN
	case ENETDOWN:
#  endif
#  ifdef EADDRNOTAVAIL
	case EADDRNOTAVAIL:
#  endif
	case EPERM:
	case EACCES:
		if(verbosity >= VERB_ALGO)
			return 1;
		return 0;
	case EINVAL:
		/* Stop 'Invalid argument for fe80::/10' addresses appearing
		 * in the logs, at low verbosity. They cannot be sent to. */
		if(addr_is_ip6linklocal(addr, addrlen)) {
			if(verbosity >= VERB_ALGO)
				return 1;
			return 0;
		}
		break;
	default:
		break;
	}
	return 1;
}


/** Select random interface and port */
static int
select_ifport(struct outside_network* outnet, struct pending* pend,
	int num_if, struct port_if* ifs)
{
	int my_if, fd, portno, inuse, tries=0;
#ifndef DISABLE_EXPLICIT_PORT_RANDOMISATION
	int reused;
#endif
	struct port_if* pif;
	/* randomly select interface and port */
	if(num_if == 0) {
		verbose(VERB_QUERY, "Need to send query but have no "
			"outgoing interfaces of that family");
		return 0;
	}
	log_assert(outnet->unused_fds);
	tries = 0;
	while(1) {
		my_if = ub_random_max(outnet->rnd, num_if);
		pif = &ifs[my_if];
#ifndef DISABLE_EXPLICIT_PORT_RANDOMISATION
		if(!shared_ports_fetch_random(outnet->shared_ports,
			pif->shpif, outnet->rnd, outnet->udp_connect,
			pif->inuse, &portno, &reused)) {
			tries++;
			if(tries < MAX_PORT_RETRY)
				continue;
			log_err("failed to find an open port, drop msg");
			return 0;
		}
		if(reused) {
			/* port already open */
			log_assert(portno < pif->inuse);
			pend->pc = pif->out[portno];
			verbose(VERB_ALGO, "using UDP if=%d port=%d",
				my_if, pend->pc->number);
			break;
		}
#else
		portno = 0;
#endif
		/* try to open new port, if fails, loop to try again */
		fd = udp_sockport(&pif->addr, pif->addrlen, pif->pfxlen,
			portno, &inuse, outnet->rnd, outnet->ip_dscp);
		if(fd == -1 && !inuse) {
			/* nonrecoverable error making socket */
#ifndef DISABLE_EXPLICIT_PORT_RANDOMISATION
			shared_ports_return_port(outnet->shared_ports,
				pif->shpif, portno);
#endif
			return 0;
		}
		if(fd != -1) {
			verbose(VERB_ALGO, "opened UDP if=%d port=%d", 
				my_if, portno);
			if(outnet->udp_connect) {
				/* connect() to the destination */
				if(connect(fd, (struct sockaddr*)&pend->addr,
					pend->addrlen) < 0) {
					if(udp_connect_needs_log(errno,
						&pend->addr, pend->addrlen)) {
						log_err_addr("udp connect failed",
							strerror(errno), &pend->addr,
							pend->addrlen);
					}
					sock_close(fd);
#ifndef DISABLE_EXPLICIT_PORT_RANDOMISATION
					shared_ports_return_port(
						outnet->shared_ports,
						pif->shpif, portno);
#endif
					return 0;
				}
			}
			/* grab fd */
			pend->pc = outnet->unused_fds;
			outnet->unused_fds = pend->pc->next;

			/* setup portcomm */
			pend->pc->next = NULL;
			pend->pc->number = portno;
			pend->pc->pif = pif;
			pend->pc->index = pif->inuse;
			pend->pc->num_outstanding = 0;
			comm_point_start_listening(pend->pc->cp, fd, -1);

			/* grab port in interface */
			pif->out[pif->inuse] = pend->pc;
			pif->inuse++;
			break;
		}
		/* failed, already in use */
#ifndef DISABLE_EXPLICIT_PORT_RANDOMISATION
		shared_ports_return_port(outnet->shared_ports, pif->shpif,
			portno);
#endif
		verbose(VERB_QUERY, "port %d in use, trying another", portno);
		tries++;
		if(tries == MAX_PORT_RETRY) {
			log_err("failed to find an open port, drop msg");
			return 0;
		}
	}
	log_assert(pend->pc);
	pend->pc->num_outstanding++;

	return 1;
}

static int
randomize_and_send_udp(struct pending* pend, sldns_buffer* packet, int timeout)
{
	struct timeval tv;
	struct outside_network* outnet = pend->sq->outnet;

	/* select id */
	if(!select_id(outnet, pend, packet)) {
		return 0;
	}

	/* select src_if, port */
	if(addr_is_ip6(&pend->addr, pend->addrlen)) {
		if(!select_ifport(outnet, pend, 
			outnet->num_ip6, outnet->ip6_ifs))
			return 0;
	} else {
		if(!select_ifport(outnet, pend, 
			outnet->num_ip4, outnet->ip4_ifs))
			return 0;
	}
	log_assert(pend->pc && pend->pc->cp);

	/* send it over the commlink */
	if(!comm_point_send_udp_msg(pend->pc->cp, packet,
		(struct sockaddr*)&pend->addr, pend->addrlen, outnet->udp_connect)) {
		portcomm_loweruse(outnet, pend->pc);
		return 0;
	}
	outnet->num_udp_outgoing++;

	/* system calls to set timeout after sending UDP to make roundtrip
	   smaller. */
#ifndef S_SPLINT_S
	tv.tv_sec = timeout/1000;
	tv.tv_usec = (timeout%1000)*1000;
#endif
	comm_timer_set(pend->timer, &tv);

#ifdef USE_DNSTAP
	/*
	 * sending src (local service)/dst (upstream) addresses over DNSTAP
	 * There are no chances to get the src (local service) addr if unbound
	 * is not configured with specific outgoing IP-addresses. So we will
	 * pass 0.0.0.0 (::) to argument for
	 * dt_msg_send_outside_query()/dt_msg_send_outside_response() calls.
	 */
	if(outnet->dtenv &&
	   (outnet->dtenv->log_resolver_query_messages ||
		outnet->dtenv->log_forwarder_query_messages)) {
			log_addr(VERB_ALGO, "from local addr", &pend->pc->pif->addr, pend->pc->pif->addrlen);
			log_addr(VERB_ALGO, "request to upstream", &pend->addr, pend->addrlen);
			dt_msg_send_outside_query(outnet->dtenv, &pend->addr, &pend->pc->pif->addr, comm_udp, NULL,
				pend->sq->zone, pend->sq->zonelen, packet);
	}
#endif
	return 1;
}

struct pending* 
pending_udp_query(struct serviced_query* sq, struct sldns_buffer* packet,
	int timeout, comm_point_callback_type* cb, void* cb_arg)
{
	struct pending* pend = (struct pending*)calloc(1, sizeof(*pend));
	if(!pend) return NULL;
	pend->outnet = sq->outnet;
	pend->sq = sq;
	pend->addrlen = sq->addrlen;
	memmove(&pend->addr, &sq->addr, sq->addrlen);
	pend->cb = cb;
	pend->cb_arg = cb_arg;
	pend->node.key = pend;
	pend->timer = comm_timer_create(sq->outnet->base, pending_udp_timer_cb,
		pend);
	if(!pend->timer) {
		free(pend);
		return NULL;
	}

	if(sq->outnet->unused_fds == NULL) {
		/* no unused fd, cannot create a new port (randomly) */
		verbose(VERB_ALGO, "no fds available, udp query waiting");
		pend->timeout = timeout;
		pend->pkt_len = sldns_buffer_limit(packet);
		pend->pkt = (uint8_t*)memdup(sldns_buffer_begin(packet),
			pend->pkt_len);
		if(!pend->pkt) {
			comm_timer_delete(pend->timer);
			free(pend);
			return NULL;
		}
		/* put at end of waiting list */
		if(sq->outnet->udp_wait_last)
			sq->outnet->udp_wait_last->next_waiting = pend;
		else 
			sq->outnet->udp_wait_first = pend;
		sq->outnet->udp_wait_last = pend;
		return pend;
	}
	log_assert(!sq->busy);
	sq->busy = 1;
	if(!randomize_and_send_udp(pend, packet, timeout)) {
		pending_delete(sq->outnet, pend);
		return NULL;
	}
	sq->busy = 0;
	return pend;
}

void
outnet_tcptimer(void* arg)
{
	struct waiting_tcp* w = (struct waiting_tcp*)arg;
	struct outside_network* outnet = w->outnet;
	verbose(VERB_CLIENT, "outnet_tcptimer");
	if(w->on_tcp_waiting_list) {
		/* it is on the waiting list */
		outnet_waiting_tcp_list_remove(outnet, w);
		waiting_tcp_callback(w, NULL, NETEVENT_TIMEOUT, NULL);
		waiting_tcp_delete(w);
	} else {
		/* it was in use */
		struct pending_tcp* pend=(struct pending_tcp*)w->next_waiting;
		reuse_cb_and_decommission(outnet, pend, NETEVENT_TIMEOUT);
	}
	use_free_buffer(outnet);
}

/** close the oldest reuse_tcp connection to make a fd and struct pend
 * available for a new stream connection */
static void
reuse_tcp_close_oldest(struct outside_network* outnet)
{
	struct reuse_tcp* reuse;
	verbose(VERB_CLIENT, "reuse_tcp_close_oldest");
	reuse = reuse_tcp_lru_snip(outnet);
	if(!reuse) return;
	/* free up */
	reuse_cb_and_decommission(outnet, reuse->pending, NETEVENT_CLOSED);
}

static uint16_t
tcp_select_id(struct outside_network* outnet, struct reuse_tcp* reuse)
{
	if(reuse)
		return reuse_tcp_select_id(reuse, outnet);
	return GET_RANDOM_ID(outnet->rnd);
}

/** find spare ID value for reuse tcp stream.  That is random and also does
 * not collide with an existing query ID that is in use or waiting */
uint16_t
reuse_tcp_select_id(struct reuse_tcp* reuse, struct outside_network* outnet)
{
	uint16_t id = 0, curid, nextid;
	const int try_random = 2000;
	int i;
	unsigned select, count, space;
	rbnode_type* node;

	/* make really sure the tree is not empty */
	if(reuse->tree_by_id.count == 0) {
		id = GET_RANDOM_ID(outnet->rnd);
		return id;
	}

	/* try to find random empty spots by picking them */
	for(i = 0; i<try_random; i++) {
		id = GET_RANDOM_ID(outnet->rnd);
		if(!reuse_tcp_by_id_find(reuse, id)) {
			return id;
		}
	}

	/* equally pick a random unused element from the tree that is
	 * not in use.  Pick a the n-th index of an unused number,
	 * then loop over the empty spaces in the tree and find it */
	log_assert(reuse->tree_by_id.count < 0xffff);
	select = ub_random_max(outnet->rnd, 0xffff - reuse->tree_by_id.count);
	/* select value now in 0 .. num free - 1 */

	count = 0; /* number of free spaces passed by */
	node = rbtree_first(&reuse->tree_by_id);
	log_assert(node && node != RBTREE_NULL); /* tree not empty */
	/* see if select is before first node */
	if(select < (unsigned)tree_by_id_get_id(node))
		return select;
	count += tree_by_id_get_id(node);
	/* perhaps select is between nodes */
	while(node && node != RBTREE_NULL) {
		rbnode_type* next = rbtree_next(node);
		if(next && next != RBTREE_NULL) {
			curid = tree_by_id_get_id(node);
			nextid = tree_by_id_get_id(next);
			log_assert(curid < nextid);
			if(curid != 0xffff && curid + 1 < nextid) {
				/* space between nodes */
				space = nextid - curid - 1;
				log_assert(select >= count);
				if(select < count + space) {
					/* here it is */
					return curid + 1 + (select - count);
				}
				count += space;
			}
		}
		node = next;
	}

	/* select is after the last node */
	/* count is the number of free positions before the nodes in the
	 * tree */
	node = rbtree_last(&reuse->tree_by_id);
	log_assert(node && node != RBTREE_NULL); /* tree not empty */
	curid = tree_by_id_get_id(node);
	log_assert(count + (0xffff-curid) + reuse->tree_by_id.count == 0xffff);
	return curid + 1 + (select - count);
}

struct waiting_tcp*
pending_tcp_query(struct serviced_query* sq, sldns_buffer* packet,
	int timeout, comm_point_callback_type* callback, void* callback_arg)
{
	struct pending_tcp* pend = sq->outnet->tcp_free;
	struct reuse_tcp* reuse = NULL;
	struct waiting_tcp* w;

	verbose(VERB_CLIENT, "pending_tcp_query");
	if(sldns_buffer_limit(packet) < sizeof(uint16_t)) {
		verbose(VERB_ALGO, "pending tcp query with too short buffer < 2");
		return NULL;
	}

	/* find out if a reused stream to the target exists */
	/* if so, take it into use */
	reuse = reuse_tcp_find(sq->outnet, &sq->addr, sq->addrlen,
		sq->ssl_upstream, sq->tls_auth_name);
	if(reuse) {
		log_reuse_tcp(VERB_CLIENT, "pending_tcp_query: found reuse", reuse);
		log_assert(reuse->pending);
		pend = reuse->pending;
		reuse_tcp_lru_touch(sq->outnet, reuse);
	}

	log_assert(!reuse || (reuse && pend));
	/* if !pend but we have reuse streams, close a reuse stream
	 * to be able to open a new one to this target, no use waiting
	 * to reuse a file descriptor while another query needs to use
	 * that buffer and file descriptor now. */
	if(!pend) {
		reuse_tcp_close_oldest(sq->outnet);
		pend = sq->outnet->tcp_free;
		log_assert(!reuse || (pend == reuse->pending));
	}

	/* allocate space to store query */
	w = (struct waiting_tcp*)malloc(sizeof(struct waiting_tcp) 
		+ sldns_buffer_limit(packet));
	if(!w) {
		return NULL;
	}
	if(!(w->timer = comm_timer_create(sq->outnet->base, outnet_tcptimer, w))) {
		free(w);
		return NULL;
	}
	w->pkt = (uint8_t*)w + sizeof(struct waiting_tcp);
	w->pkt_len = sldns_buffer_limit(packet);
	memmove(w->pkt, sldns_buffer_begin(packet), w->pkt_len);
	w->id = tcp_select_id(sq->outnet, reuse);
	LDNS_ID_SET(w->pkt, w->id);
	memcpy(&w->addr, &sq->addr, sq->addrlen);
	w->addrlen = sq->addrlen;
	w->outnet = sq->outnet;
	w->on_tcp_waiting_list = 0;
	w->next_waiting = NULL;
	w->cb = callback;
	w->cb_arg = callback_arg;
	w->ssl_upstream = sq->ssl_upstream;
	if(sq->tls_auth_name) {
		w->tls_auth_name = strdup(sq->tls_auth_name);
		if(!w->tls_auth_name) {
			comm_timer_delete(w->timer);
			free(w);
			return NULL;
		}
	} else {
		w->tls_auth_name = NULL;
	}
	w->timeout = timeout;
	w->id_node.key = NULL;
	w->write_wait_prev = NULL;
	w->write_wait_next = NULL;
	w->write_wait_queued = 0;
	w->error_count = 0;
#ifdef USE_DNSTAP
	w->sq = NULL;
#endif
	w->in_cb_and_decommission = 0;
	if(pend) {
		/* we have a buffer available right now */
		if(reuse) {
			log_assert(reuse == &pend->reuse);
			/* reuse existing fd, write query and continue */
			/* store query in tree by id */
			verbose(VERB_CLIENT, "pending_tcp_query: reuse, store");
			w->next_waiting = (void*)pend;
			reuse_tree_by_id_insert(&pend->reuse, w);
			/* can we write right now? */
			if(pend->query == NULL) {
				/* write straight away */
				/* stop the timer on read of the fd */
				comm_point_stop_listening(pend->c);
				pend->query = w;
				outnet_tcp_take_query_setup(pend->c->fd, pend,
					w);
			} else {
				/* put it in the waiting list for
				 * this stream */
				reuse_write_wait_push_back(&pend->reuse, w);
			}
		} else {
			/* create new fd and connect to addr, setup to
			 * write query */
			verbose(VERB_CLIENT, "pending_tcp_query: new fd, connect");
			rbtree_init(&pend->reuse.tree_by_id, reuse_id_cmp);
			pend->reuse.pending = pend;
			memcpy(&pend->reuse.addr, &sq->addr, sq->addrlen);
			pend->reuse.addrlen = sq->addrlen;
			if(!outnet_tcp_take_into_use(w)) {
				waiting_tcp_delete(w);
				return NULL;
			}
		}
#ifdef USE_DNSTAP
		if(sq->outnet->dtenv &&
		   (sq->outnet->dtenv->log_resolver_query_messages ||
		    sq->outnet->dtenv->log_forwarder_query_messages)) {
			/* use w->pkt, because it has the ID value */
			sldns_buffer tmp;
			sldns_buffer_init_frm_data(&tmp, w->pkt, w->pkt_len);
			dt_msg_send_outside_query(sq->outnet->dtenv, &sq->addr,
				&pend->pi->addr, comm_tcp, NULL, sq->zone,
				sq->zonelen, &tmp);
		}
#endif
	} else {
		/* queue up */
		/* waiting for a buffer on the outside network buffer wait
		 * list */
		verbose(VERB_CLIENT, "pending_tcp_query: queue to wait");
#ifdef USE_DNSTAP
		w->sq = sq;
#endif
		outnet_waiting_tcp_list_add(sq->outnet, w, 1);
	}
	return w;
}

/** create query for serviced queries */
static void
serviced_gen_query(sldns_buffer* buff, uint8_t* qname, size_t qnamelen, 
	uint16_t qtype, uint16_t qclass, uint16_t flags)
{
	sldns_buffer_clear(buff);
	/* skip id */
	sldns_buffer_write_u16(buff, flags);
	sldns_buffer_write_u16(buff, 1); /* qdcount */
	sldns_buffer_write_u16(buff, 0); /* ancount */
	sldns_buffer_write_u16(buff, 0); /* nscount */
	sldns_buffer_write_u16(buff, 0); /* arcount */
	sldns_buffer_write(buff, qname, qnamelen);
	sldns_buffer_write_u16(buff, qtype);
	sldns_buffer_write_u16(buff, qclass);
	sldns_buffer_flip(buff);
}

/** lookup serviced query in serviced query rbtree */
static struct serviced_query*
lookup_serviced(struct outside_network* outnet, sldns_buffer* buff, int dnssec,
	struct sockaddr_storage* addr, socklen_t addrlen,
	struct edns_option* opt_list, int tcp_upstream, int ssl_upstream,
	char* tls_auth_name, char* https_path)
{
	struct serviced_query key;
	key.node.key = &key;
	/* the transport fields that serviced_cmp compares */
	key.tcp_upstream = tcp_upstream;
	key.ssl_upstream = ssl_upstream;
	key.tls_auth_name = tls_auth_name;
	key.https_path = https_path;
	key.qbuf = sldns_buffer_begin(buff);
	key.qbuflen = sldns_buffer_limit(buff);
	key.dnssec = dnssec;
	memcpy(&key.addr, addr, addrlen);
	key.addrlen = addrlen;
	key.outnet = outnet;
	key.opt_list = opt_list;
	return (struct serviced_query*)rbtree_search(outnet->serviced, &key);
}

void
serviced_timer_cb(void* arg)
{
	struct serviced_query* sq = (struct serviced_query*)arg;
	struct outside_network* outnet = sq->outnet;
	verbose(VERB_ALGO, "serviced send timer");
	/* By the time this cb is called, if we don't have any registered
	 * callbacks for this serviced_query anymore; do not send. */
	if(!sq->cblist)
		goto delete;
	/* perform first network action */
	if(sq->https_path) {
		/* DNS-over-HTTPS; test it first, since ssl_upstream is set
		 * as well */
		if(!serviced_doh_send(sq, outnet->udp_buff))
			goto delete;
	} else if(outnet->do_udp && !(sq->tcp_upstream || sq->ssl_upstream)) {
		if(!serviced_udp_send(sq, outnet->udp_buff))
			goto delete;
	} else {
		if(!serviced_tcp_send(sq, outnet->udp_buff))
			goto delete;
	}
	/* Maybe by this time we don't have callbacks attached anymore. Don't
	 * proactively try to delete; let it run and maybe another callback
	 * will get attached by the time we get an answer. */
	return;
delete:
	serviced_callbacks(sq, NETEVENT_CLOSED, NULL, NULL);
}

/** Create new serviced entry */
static struct serviced_query*
serviced_create(struct outside_network* outnet, sldns_buffer* buff, int dnssec,
	int want_dnssec, int nocaps, int tcp_upstream, int ssl_upstream,
	char* tls_auth_name, char* https_path,
	struct sockaddr_storage* addr, socklen_t addrlen,
	uint8_t* zone, size_t zonelen, int qtype, struct edns_option* opt_list,
	size_t pad_queries_block_size, struct alloc_cache* alloc,
	struct regional* region)
{
	struct serviced_query* sq = (struct serviced_query*)malloc(sizeof(*sq));
	struct timeval t;
#ifdef UNBOUND_DEBUG
	rbnode_type* ins;
#endif
	if(!sq) {
		alloc_reg_release(alloc, region);
		return NULL;
	}
	sq->node.key = sq;
	sq->alloc = alloc;
	sq->region = region;
	sq->qbuf = regional_alloc_init(region, sldns_buffer_begin(buff),
		sldns_buffer_limit(buff));
	if(!sq->qbuf) {
		alloc_reg_release(alloc, region);
		free(sq);
		return NULL;
	}
	sq->qbuflen = sldns_buffer_limit(buff);
	sq->zone = regional_alloc_init(region, zone, zonelen);
	if(!sq->zone) {
		alloc_reg_release(alloc, region);
		free(sq);
		return NULL;
	}
	sq->zonelen = zonelen;
	sq->qtype = qtype;
	sq->dnssec = dnssec;
	sq->want_dnssec = want_dnssec;
	sq->nocaps = nocaps;
	sq->tcp_upstream = tcp_upstream;
	sq->ssl_upstream = ssl_upstream;
	if(tls_auth_name) {
		sq->tls_auth_name = regional_strdup(region, tls_auth_name);
		if(!sq->tls_auth_name) {
			alloc_reg_release(alloc, region);
			free(sq);
			return NULL;
		}
	} else {
		sq->tls_auth_name = NULL;
	}
	if(https_path) {
		sq->https_path = regional_strdup(region, https_path);
		if(!sq->https_path) {
			alloc_reg_release(alloc, region);
			free(sq);
			return NULL;
		}
	} else {
		sq->https_path = NULL;
	}
	memcpy(&sq->addr, addr, addrlen);
	sq->addrlen = addrlen;
	sq->opt_list = opt_list;
	sq->busy = 0;
	sq->timer = comm_timer_create(outnet->base, serviced_timer_cb, sq);
	if(!sq->timer) {
		alloc_reg_release(alloc, region);
		free(sq);
		return NULL;
	}
	memset(&t, 0, sizeof(t));
	comm_timer_set(sq->timer, &t);
	sq->outnet = outnet;
	sq->cblist = NULL;
	sq->pending = NULL;
	sq->status = serviced_initial;
	sq->retry = 0;
	sq->to_be_deleted = 0;
	sq->padding_block_size = pad_queries_block_size;
#ifdef UNBOUND_DEBUG
	ins =
#else
	(void)
#endif
	rbtree_insert(outnet->serviced, &sq->node);
	log_assert(ins != NULL); /* must not be already present */
	return sq;
}

/** reuse tcp stream, remove serviced query from stream,
 * return true if the stream is kept, false if it is to be closed */
static int
reuse_tcp_remove_serviced_keep(struct waiting_tcp* w,
	struct serviced_query* sq)
{
	struct pending_tcp* pend_tcp = (struct pending_tcp*)w->next_waiting;
	verbose(VERB_CLIENT, "reuse_tcp_remove_serviced_keep");
	/* remove the callback. let query continue to write to not cancel
	 * the stream itself.  also keep it as an entry in the tree_by_id,
	 * in case the answer returns (that we no longer want), but we cannot
	 * pick the same ID number meanwhile */
	w->cb = NULL;
	/* see if can be entered in reuse tree
	 * for that the FD has to be non-1 */
	if(pend_tcp->c->fd == -1) {
		verbose(VERB_CLIENT, "reuse_tcp_remove_serviced_keep: -1 fd");
		return 0;
	}
	/* if in tree and used by other queries */
	if(pend_tcp->reuse.node.key) {
		verbose(VERB_CLIENT, "reuse_tcp_remove_serviced_keep: in use by other queries");
		/* do not reset the keepalive timer, for that
		 * we'd need traffic, and this is where the serviced is
		 * removed due to state machine internal reasons,
		 * eg. iterator no longer interested in this query */
		return 1;
	}
	/* if still open and want to keep it open */
	if(pend_tcp->c->fd != -1 && sq->outnet->tcp_reuse.count <
		sq->outnet->tcp_reuse_max) {
		verbose(VERB_CLIENT, "reuse_tcp_remove_serviced_keep: keep open");
		/* set a keepalive timer on it */
		if(!reuse_tcp_insert(sq->outnet, pend_tcp)) {
			return 0;
		}
		reuse_tcp_setup_timeout(pend_tcp, sq->outnet->tcp_reuse_timeout);
		return 1;
	}
	return 0;
}

/** cleanup serviced query entry */
static void
serviced_delete(struct serviced_query* sq)
{
	verbose(VERB_CLIENT, "serviced_delete");
	if(sq->pending && sq->status == serviced_query_DOH) {
		/* cancel the DNS-over-HTTPS query: close its connection or
		 * remove it from the wait list */
		struct doh_query* doh = (struct doh_query*)sq->pending;
		verbose(VERB_CLIENT, "serviced_delete: DOH");
		doh->sq = NULL;
		sq->pending = NULL;
		doh_query_delete(doh);
	} else if(sq->pending) {
		/* clear up the pending query */
		if(sq->status == serviced_query_UDP_EDNS ||
			sq->status == serviced_query_UDP ||
			sq->status == serviced_query_UDP_EDNS_FRAG ||
			sq->status == serviced_query_UDP_EDNS_fallback) {
			struct pending* p = (struct pending*)sq->pending;
			verbose(VERB_CLIENT, "serviced_delete: UDP");
			if(p->pc)
				portcomm_loweruse(sq->outnet, p->pc);
			pending_delete(sq->outnet, p);
			/* this call can cause reentrant calls back into the
			 * mesh */
			outnet_send_wait_udp(sq->outnet);
		} else {
			struct waiting_tcp* w = (struct waiting_tcp*)
				sq->pending;
			verbose(VERB_CLIENT, "serviced_delete: TCP");
			log_assert(!(w->write_wait_queued && w->on_tcp_waiting_list));
			/* if on stream-write-waiting list then
			 * remove from waiting list and waiting_tcp_delete */
			if(w->write_wait_queued) {
				struct pending_tcp* pend =
					(struct pending_tcp*)w->next_waiting;
				verbose(VERB_CLIENT, "serviced_delete: writewait");
				if(!w->in_cb_and_decommission)
					reuse_tree_by_id_delete(&pend->reuse, w);
				reuse_write_wait_remove(&pend->reuse, w);
				if(!w->in_cb_and_decommission)
					waiting_tcp_delete(w);
			} else if(!w->on_tcp_waiting_list) {
				struct pending_tcp* pend =
					(struct pending_tcp*)w->next_waiting;
				verbose(VERB_CLIENT, "serviced_delete: tcpreusekeep");
				/* w needs to stay on tree_by_id to not assign
				 * the same ID; remove the callback since its
				 * serviced_query will be gone. */
				w->cb = NULL;
				if(!reuse_tcp_remove_serviced_keep(w, sq)) {
					if(!w->in_cb_and_decommission)
						reuse_cb_and_decommission(sq->outnet,
							pend, NETEVENT_CLOSED);
					use_free_buffer(sq->outnet);
				}
				sq->pending = NULL;
			} else {
				verbose(VERB_CLIENT, "serviced_delete: tcpwait");
				outnet_waiting_tcp_list_remove(sq->outnet, w);
				if(!w->in_cb_and_decommission)
					waiting_tcp_delete(w);
			}
		}
	}
	/* does not delete from tree, caller has to do that */
	serviced_node_del(&sq->node, NULL);
}

/** perturb a dname capitalization randomly */
static void
serviced_perturb_qname(struct ub_randstate* rnd, uint8_t* qbuf, size_t len)
{
	uint8_t lablen;
	uint8_t* d = qbuf + 10;
	long int random = 0;
	int bits = 0;
	log_assert(len >= 10 + 5 /* offset qname, root, qtype, qclass */);
	(void)len;
	lablen = *d++;
	while(lablen) {
		while(lablen--) {
			/* only perturb A-Z, a-z */
			if(isalpha((unsigned char)*d)) {
				/* get a random bit */	
				if(bits == 0) {
					random = ub_random(rnd);
					bits = 30;
				}
				if((random & 0x1)) {
					*d = (uint8_t)toupper((unsigned char)*d);
				} else {
					*d = (uint8_t)tolower((unsigned char)*d);
				}
				random >>= 1;
				bits--;
			}
			d++;
		}
		lablen = *d++;
	}
	if(verbosity >= VERB_ALGO) {
		char buf[LDNS_MAX_DOMAINLEN];
		dname_str(qbuf+10, buf);
		verbose(VERB_ALGO, "qname perturbed to %s", buf);
	}
}

static uint16_t
serviced_query_udp_size(struct serviced_query* sq, enum serviced_query_status status) {
	uint16_t udp_size;
	if(status == serviced_query_UDP_EDNS_FRAG) {
		if(addr_is_ip6(&sq->addr, sq->addrlen)) {
			if(EDNS_FRAG_SIZE_IP6 < EDNS_ADVERTISED_SIZE)
				udp_size = EDNS_FRAG_SIZE_IP6;
			else	udp_size = EDNS_ADVERTISED_SIZE;
		} else {
			if(EDNS_FRAG_SIZE_IP4 < EDNS_ADVERTISED_SIZE)
				udp_size = EDNS_FRAG_SIZE_IP4;
			else	udp_size = EDNS_ADVERTISED_SIZE;
		}
	} else {
		udp_size = EDNS_ADVERTISED_SIZE;
	}
	return udp_size;
}

/** put serviced query into a buffer */
static void
serviced_encode(struct serviced_query* sq, sldns_buffer* buff, int with_edns)
{
	/* if we are using 0x20 bits for ID randomness, perturb them */
	if(sq->outnet->use_caps_for_id && !sq->nocaps) {
		serviced_perturb_qname(sq->outnet->rnd, sq->qbuf, sq->qbuflen);
	}
	/* generate query */
	sldns_buffer_clear(buff);
	sldns_buffer_write_u16(buff, 0); /* id placeholder */
	sldns_buffer_write(buff, sq->qbuf, sq->qbuflen);
	sldns_buffer_flip(buff);
	if(with_edns) {
		/* add edns section */
		struct edns_data edns;
		struct edns_option padding_option;
		edns.edns_present = 1;
		edns.ext_rcode = 0;
		edns.edns_version = EDNS_ADVERTISED_VERSION;
		edns.opt_list_in = NULL;
		edns.opt_list_out = sq->opt_list;
		edns.opt_list_inplace_cb_out = NULL;
		edns.udp_size = serviced_query_udp_size(sq, sq->status);
		edns.bits = 0;
		if((sq->dnssec & EDNS_DO))
			edns.bits = EDNS_DO;
		if((sq->dnssec & BIT_CD))
			LDNS_CD_SET(sldns_buffer_begin(buff));
		if (sq->ssl_upstream && sq->padding_block_size) {
			padding_option.opt_code = LDNS_EDNS_PADDING;
			padding_option.opt_len = 0;
			padding_option.opt_data = NULL;
			padding_option.next = edns.opt_list_out;
			edns.opt_list_out = &padding_option;
			edns.padding_block_size = sq->padding_block_size;
		}
		attach_edns_record(buff, &edns);
	}
}

/**
 * Perform serviced query UDP sending operation.
 * Sends UDP with EDNS, unless infra host marked non EDNS.
 * @param sq: query to send.
 * @param buff: buffer scratch space.
 * @return 0 on error.
 */
static int
serviced_udp_send(struct serviced_query* sq, sldns_buffer* buff)
{
	int rtt, vs;
	uint8_t edns_lame_known;
	time_t now = *sq->outnet->now_secs;

	if(!infra_host(sq->outnet->infra, &sq->addr, sq->addrlen, sq->zone,
		sq->zonelen, now, &vs, &edns_lame_known, &rtt))
		return 0;
	sq->last_rtt = rtt;
	verbose(VERB_ALGO, "EDNS lookup known=%d vs=%d", edns_lame_known, vs);
	if(sq->status == serviced_initial) {
		if(vs != -1) {
			sq->status = serviced_query_UDP_EDNS;
		} else { 	
			sq->status = serviced_query_UDP; 
		}
	}
	serviced_encode(sq, buff, (sq->status == serviced_query_UDP_EDNS) ||
		(sq->status == serviced_query_UDP_EDNS_FRAG));
	sq->last_sent_time = *sq->outnet->now_tv;
	sq->edns_lame_known = (int)edns_lame_known;
	verbose(VERB_ALGO, "serviced query UDP timeout=%d msec", rtt);
	sq->pending = pending_udp_query(sq, buff, rtt,
		serviced_udp_callback, sq);
	if(!sq->pending)
		return 0;
	return 1;
}

/** check that perturbed qname is identical */
static int
serviced_check_qname(sldns_buffer* pkt, uint8_t* qbuf, size_t qbuflen)
{
	uint8_t* d1 = sldns_buffer_begin(pkt)+12;
	uint8_t* d2 = qbuf+10;
	uint8_t len1, len2;
	int count = 0;
	if(sldns_buffer_limit(pkt) < 12+1+4) /* packet too small for qname */
		return 0;
	log_assert(qbuflen >= 15 /* 10 header, root, type, class */);
	len1 = *d1++;
	len2 = *d2++;
	while(len1 != 0 || len2 != 0) {
		if(LABEL_IS_PTR(len1)) {
			/* check if we can read *d1 with compression ptr rest */
			if(d1 >= sldns_buffer_at(pkt, sldns_buffer_limit(pkt)))
				return 0;
			d1 = sldns_buffer_begin(pkt)+PTR_OFFSET(len1, *d1);
			/* check if we can read the destination *d1 */
			if(d1 >= sldns_buffer_at(pkt, sldns_buffer_limit(pkt)))
				return 0;
			len1 = *d1++;
			if(count++ > MAX_COMPRESS_PTRS)
				return 0;
			continue;
		}
		if(d2 > qbuf+qbuflen)
			return 0;
		if(len1 != len2)
			return 0;
		if(len1 > LDNS_MAX_LABELLEN)
			return 0;
		/* check len1 + 1(next length) are okay to read */
		if(d1+len1 >= sldns_buffer_at(pkt, sldns_buffer_limit(pkt)))
			return 0;
		log_assert(len1 <= LDNS_MAX_LABELLEN);
		log_assert(len2 <= LDNS_MAX_LABELLEN);
		log_assert(len1 == len2 && len1 != 0);
		/* compare the labels - bitwise identical */
		if(memcmp(d1, d2, len1) != 0)
			return 0;
		d1 += len1;
		d2 += len2;
		len1 = *d1++;
		len2 = *d2++;
	}
	return 1;
}

/** call the callbacks for a serviced query */
static void
serviced_callbacks(struct serviced_query* sq, int error, struct comm_point* c,
	struct comm_reply* rep)
{
	struct service_callback* p;
	int dobackup = (sq->cblist && sq->cblist->next); /* >1 cb*/
	uint8_t *backup_p = NULL;
	size_t backlen = 0;
#ifdef UNBOUND_DEBUG
	rbnode_type* rem =
#else
	(void)
#endif
	/* remove from tree, and schedule for deletion, so that callbacks
	 * can safely deregister themselves and even create new serviced
	 * queries that are identical to this one. */
	rbtree_delete(sq->outnet->serviced, sq);
	log_assert(rem); /* should have been present */
	sq->to_be_deleted = 1; 
	verbose(VERB_ALGO, "svcd callbacks start");
	if(sq->outnet->use_caps_for_id && error == NETEVENT_NOERROR && c &&
		!sq->nocaps && sq->qtype != LDNS_RR_TYPE_PTR) {
		/* for type PTR do not check perturbed name in answer,
		 * compatibility with cisco dns guard boxes that mess up
		 * reverse queries 0x20 contents */
		/* noerror and nxdomain must have a qname in reply */
		if(sldns_buffer_read_u16_at(c->buffer, 4) == 0 &&
			(LDNS_RCODE_WIRE(sldns_buffer_begin(c->buffer))
				== LDNS_RCODE_NOERROR || 
			 LDNS_RCODE_WIRE(sldns_buffer_begin(c->buffer))
				== LDNS_RCODE_NXDOMAIN)) {
			verbose(VERB_DETAIL, "no qname in reply to check 0x20ID");
			log_addr(VERB_DETAIL, "from server", 
				&sq->addr, sq->addrlen);
			log_buf(VERB_DETAIL, "for packet", c->buffer);
			error = NETEVENT_CLOSED;
			c = NULL;
		} else if(sldns_buffer_read_u16_at(c->buffer, 4) > 0 &&
			!serviced_check_qname(c->buffer, sq->qbuf, 
			sq->qbuflen)) {
			verbose(VERB_DETAIL, "wrong 0x20-ID in reply qname");
			log_addr(VERB_DETAIL, "from server", 
				&sq->addr, sq->addrlen);
			log_buf(VERB_DETAIL, "for packet", c->buffer);
			error = NETEVENT_CAPSFAIL;
			/* and cleanup too */
			pkt_dname_tolower(c->buffer, 
				sldns_buffer_at(c->buffer, 12));
		} else {
			verbose(VERB_ALGO, "good 0x20-ID in reply qname");
			/* cleanup caps, prettier cache contents. */
			pkt_dname_tolower(c->buffer, 
				sldns_buffer_at(c->buffer, 12));
		}
	}
	if(dobackup && c) {
		/* make a backup of the query, since the querystate processing
		 * may send outgoing queries that overwrite the buffer.
		 * use secondary buffer to store the query.
		 * This is a data copy, but faster than packet to server */
		backlen = sldns_buffer_limit(c->buffer);
		backup_p = regional_alloc_init(sq->region,
			sldns_buffer_begin(c->buffer), backlen);
		if(!backup_p) {
			log_err("malloc failure in serviced query callbacks");
			error = NETEVENT_CLOSED;
			c = NULL;
		}
		sq->outnet->svcd_overhead = backlen;
	}
	/* test the actual sq->cblist, because the next elem could be deleted*/
	while((p=sq->cblist) != NULL) {
		sq->cblist = p->next; /* remove this element */
		if(dobackup && c) {
			sldns_buffer_clear(c->buffer);
			sldns_buffer_write(c->buffer, backup_p, backlen);
			sldns_buffer_flip(c->buffer);
		}
		fptr_ok(fptr_whitelist_serviced_query(p->cb));
		(void)(*p->cb)(c, p->cb_arg, error, rep);
	}
	if(backup_p) {
		sq->outnet->svcd_overhead = 0;
	}
	verbose(VERB_ALGO, "svcd callbacks end");
	log_assert(sq->cblist == NULL);
	serviced_delete(sq);
}

int 
serviced_tcp_callback(struct comm_point* c, void* arg, int error,
        struct comm_reply* rep)
{
	struct serviced_query* sq = (struct serviced_query*)arg;
	struct comm_reply r2;
#ifdef USE_DNSTAP
	struct waiting_tcp* w = (struct waiting_tcp*)sq->pending;
	struct pending_tcp* pend_tcp = NULL;
	struct port_if* pi = NULL;
	if(w && !w->on_tcp_waiting_list && w->next_waiting) {
		pend_tcp = (struct pending_tcp*)w->next_waiting;
		pi = pend_tcp->pi;
	}
#endif
	sq->pending = NULL; /* removed after this callback */
	if(error != NETEVENT_NOERROR)
		log_addr(VERB_QUERY, "tcp error for address", 
			&sq->addr, sq->addrlen);
	if(error==NETEVENT_NOERROR)
		infra_update_tcp_works(sq->outnet->infra, &sq->addr,
			sq->addrlen, sq->zone, sq->zonelen);
#ifdef USE_DNSTAP
	/*
	 * sending src (local service)/dst (upstream) addresses over DNSTAP
	 */
	if(error==NETEVENT_NOERROR && pi && sq->outnet->dtenv &&
	   (sq->outnet->dtenv->log_resolver_response_messages ||
	    sq->outnet->dtenv->log_forwarder_response_messages)) {
		log_addr(VERB_ALGO, "response from upstream", &sq->addr, sq->addrlen);
		log_addr(VERB_ALGO, "to local addr", &pi->addr, pi->addrlen);
		dt_msg_send_outside_response(sq->outnet->dtenv, &sq->addr,
			&pi->addr, c->type, c->ssl, sq->zone, sq->zonelen, sq->qbuf,
			sq->qbuflen, &sq->last_sent_time, sq->outnet->now_tv,
			c->buffer);
	}
#endif
	if(error==NETEVENT_NOERROR && sq->status == serviced_query_TCP_EDNS &&
		(LDNS_RCODE_WIRE(sldns_buffer_begin(c->buffer)) == 
		LDNS_RCODE_FORMERR || LDNS_RCODE_WIRE(sldns_buffer_begin(
		c->buffer)) == LDNS_RCODE_NOTIMPL) ) {
		/* attempt to fallback to nonEDNS */
		sq->status = serviced_query_TCP_EDNS_fallback;
		serviced_tcp_initiate(sq, c->buffer);
		return 0;
	} else if(error==NETEVENT_NOERROR && 
		sq->status == serviced_query_TCP_EDNS_fallback &&
			(LDNS_RCODE_WIRE(sldns_buffer_begin(c->buffer)) == 
			LDNS_RCODE_NOERROR || LDNS_RCODE_WIRE(
			sldns_buffer_begin(c->buffer)) == LDNS_RCODE_NXDOMAIN 
			|| LDNS_RCODE_WIRE(sldns_buffer_begin(c->buffer)) 
			== LDNS_RCODE_YXDOMAIN)) {
		/* the fallback produced a result that looks promising, note
		 * that this server should be approached without EDNS */
		/* only store noEDNS in cache if domain is noDNSSEC */
		if(!sq->want_dnssec)
		  if(!infra_edns_update(sq->outnet->infra, &sq->addr, 
			sq->addrlen, sq->zone, sq->zonelen, -1,
			*sq->outnet->now_secs))
			log_err("Out of memory caching no edns for host");
		sq->status = serviced_query_TCP;
	}
	if(sq->tcp_upstream || sq->ssl_upstream) {
	    struct timeval now = *sq->outnet->now_tv;
	    if(error!=NETEVENT_NOERROR) {
	        if(!infra_rtt_update(sq->outnet->infra, &sq->addr,
		    sq->addrlen, sq->zone, sq->zonelen, sq->qtype,
		    -1, sq->last_rtt, (time_t)now.tv_sec))
		    log_err("out of memory in TCP exponential backoff.");
	    } else if(now.tv_sec > sq->last_sent_time.tv_sec ||
		(now.tv_sec == sq->last_sent_time.tv_sec &&
		now.tv_usec > sq->last_sent_time.tv_usec)) {
		/* convert from microseconds to milliseconds */
		int roundtime = ((int)(now.tv_sec - sq->last_sent_time.tv_sec))*1000
		  + ((int)now.tv_usec - (int)sq->last_sent_time.tv_usec)/1000;
		verbose(VERB_ALGO, "measured TCP-time at %d msec", roundtime);
		log_assert(roundtime >= 0);
		/* only store if less then AUTH_TIMEOUT seconds, it could be
		 * huge due to system-hibernated and we woke up */
		if(roundtime < 60000) {
		    if(!infra_rtt_update(sq->outnet->infra, &sq->addr,
			sq->addrlen, sq->zone, sq->zonelen, sq->qtype,
			roundtime, sq->last_rtt, (time_t)now.tv_sec))
			log_err("out of memory noting rtt.");
		}
	    }
	}
	/* insert address into reply info */
	if(!rep) {
		/* create one if there isn't (on errors) */
		rep = &r2;
		r2.c = c;
	}
	memcpy(&rep->remote_addr, &sq->addr, sq->addrlen);
	rep->remote_addrlen = sq->addrlen;
	serviced_callbacks(sq, error, c, rep);
	return 0;
}

static void
serviced_tcp_initiate(struct serviced_query* sq, sldns_buffer* buff)
{
	verbose(VERB_ALGO, "initiate TCP query %s", 
		sq->status==serviced_query_TCP_EDNS?"EDNS":"");
	serviced_encode(sq, buff, sq->status == serviced_query_TCP_EDNS);
	sq->last_sent_time = *sq->outnet->now_tv;
	log_assert(!sq->busy);
	sq->busy = 1;
	sq->pending = pending_tcp_query(sq, buff, sq->outnet->tcp_auth_query_timeout,
		serviced_tcp_callback, sq);
	sq->busy = 0;
	if(!sq->pending) {
		/* delete from tree so that a retry by above layer does not
		 * clash with this entry */
		verbose(VERB_ALGO, "serviced_tcp_initiate: failed to send tcp query");
		serviced_callbacks(sq, NETEVENT_CLOSED, NULL, NULL);
	}
}

/** Send serviced query over TCP return false on initial failure */
static int
serviced_tcp_send(struct serviced_query* sq, sldns_buffer* buff)
{
	int vs, rtt, timeout;
	uint8_t edns_lame_known;
	if(!infra_host(sq->outnet->infra, &sq->addr, sq->addrlen, sq->zone,
		sq->zonelen, *sq->outnet->now_secs, &vs, &edns_lame_known,
		&rtt))
		return 0;
	sq->last_rtt = rtt;
	if(vs != -1)
		sq->status = serviced_query_TCP_EDNS;
	else 	sq->status = serviced_query_TCP;
	serviced_encode(sq, buff, sq->status == serviced_query_TCP_EDNS);
	sq->last_sent_time = *sq->outnet->now_tv;
	if(sq->tcp_upstream || sq->ssl_upstream) {
		timeout = rtt;
		if(rtt >= UNKNOWN_SERVER_NICENESS && rtt < sq->outnet->tcp_auth_query_timeout)
			timeout = sq->outnet->tcp_auth_query_timeout;
	} else {
		timeout = sq->outnet->tcp_auth_query_timeout;
	}
	log_assert(!sq->busy);
	sq->busy = 1;
	sq->pending = pending_tcp_query(sq, buff, timeout,
		serviced_tcp_callback, sq);
	sq->busy = 0;
	return sq->pending != NULL;
}

/*
 * DNS-over-HTTPS (RFC 8484) upstream, the HTTP/1.1 path.
 * Each query is an HTTP/1.1 POST over its own TLS connection
 * (Connection: close), through the http client comm point that the
 * auth-zone downloads also use. Everything below serviced_doh_send is
 * private to this transport; above it, the serviced query and the
 * callbacks work as for DNS-over-TLS.
 */

/** printf into a buffer, return 0 if it does not fit (sldns_buffer_printf
 * would move the position past the end on truncation) */
static int
doh_buf_printf(sldns_buffer* buf, const char* format, ...)
	ATTR_FORMAT(printf, 2, 3);

static int
doh_buf_printf(sldns_buffer* buf, const char* format, ...)
{
	va_list args;
	int written;
	size_t remaining = sldns_buffer_remaining(buf);
	va_start(args, format);
	written = vsnprintf((char*)sldns_buffer_current(buf), remaining,
		format, args);
	va_end(args);
	if(written < 0 || (size_t)written >= remaining)
		return 0;
	sldns_buffer_skip(buf, (ssize_t)written);
	return 1;
}

/** true if the string can be put in an HTTP request line or header
 * as is: printable ASCII without spaces, no CR or LF */
static int
doh_str_is_token(const char* s)
{
	if(!s || !*s)
		return 0;
	for(; *s; s++) {
		if((unsigned char)*s <= 0x20 || (unsigned char)*s >= 0x7f)
			return 0;
	}
	return 1;
}

int
doh_build_request(sldns_buffer* buf, char* host, int port, char* path,
	uint8_t* msg, size_t msglen, const char* ua)
{
	char portstr[16];
	/* refuse values that would break the request line or headers */
	if(!doh_str_is_token(host) || !doh_str_is_token(path) ||
		path[0] != '/')
		return 0;
	sldns_buffer_clear(buf);
	/* RFC 8484 section 4.1: POST, with the DNS message as the body */
	if(!doh_buf_printf(buf, "POST %s HTTP/1.1\r\n", path))
		return 0;
	/* RFC 9112 section 3.2: Host is the authority of the target URI,
	 * https://host[:port]/path; the port is left out when it is the
	 * https default, 443. The authname is a DNS name; bracket an IPv6
	 * literal. */
	if(port > 0 && port != UNBOUND_DNS_OVER_HTTPS_PORT)
		snprintf(portstr, sizeof(portstr), ":%d", port);
	else	portstr[0] = 0;
	if(!doh_buf_printf(buf, (strchr(host, ':')?"Host: [%s]%s\r\n":
		"Host: %s%s\r\n"), host, portstr))
		return 0;
	if(ua && !doh_buf_printf(buf, "User-Agent: %s\r\n", ua))
		return 0;
	/* RFC 8484 section 4.1: SHOULD send Accept; section 6: the media
	 * type is application/dns-message. HTTP/1.1 framing of a body sent
	 * without chunked encoding needs Content-Length. */
	if(!doh_buf_printf(buf, "Accept: application/dns-message\r\n"
		"Content-Type: application/dns-message\r\n"
		"Content-Length: %u\r\n"
		"Connection: close\r\n"
		"\r\n", (unsigned)msglen))
		return 0;
	if(sldns_buffer_remaining(buf) < msglen)
		return 0;
	sldns_buffer_write(buf, msg, msglen);
	sldns_buffer_flip(buf);
	return 1;
}

int
doh_query_timeout(int rtt, int auth_timeout)
{
	/* the same timeout as DNS-over-TLS */
	long long timeout = rtt;
	if(rtt >= UNKNOWN_SERVER_NICENESS && rtt < auth_timeout)
		timeout = auth_timeout;
	/* capped so that a query never waits more than twice the
	 * tcp-auth-query-timeout; computed in long long, a large value
	 * does not overflow. A value of 0 has no cap, as for DoT. */
	if(auth_timeout > 0 && timeout > 2*(long long)auth_timeout)
		timeout = 2*(long long)auth_timeout;
	/* and at most the largest rtt, infra-cache-max-rtt, which keeps
	 * the deadline arithmetic in msec within an int */
	if(timeout > RTT_MAX_TIMEOUT)
		timeout = RTT_MAX_TIMEOUT;
	/* a timeout of a few msec fails every query; the minimum wins
	 * over the cap */
	if(timeout < RTT_MIN_TIMEOUT)
		timeout = RTT_MIN_TIMEOUT;
	return (int)timeout;
}

int
outnet_doh_set_user_agent(struct outside_network* outnet,
	struct config_file* cfg)
{
	char* ua = NULL;
	if(!cfg->hide_http_user_agent) {
		/* config_read and config_set_option refuse control bytes */
		if(cfg->http_user_agent && cfg->http_user_agent[0])
			ua = strdup(cfg->http_user_agent);
		else	ua = strdup(PACKAGE_NAME "/" PACKAGE_VERSION);
		if(!ua) {
			log_err("DNS-over-HTTPS: out of memory");
			return 0;
		}
	}
	free(outnet->doh_user_agent);
	outnet->doh_user_agent = ua;
	return 1;
}

/** skip a domain name in a DNS message, with compression pointers.
 * returns 0 if malformed. */
static int
doh_skip_name(uint8_t* pkt, size_t len, size_t* pos)
{
	while(*pos < len) {
		uint8_t lab = pkt[*pos];
		if((lab&0xc0) == 0xc0) {
			if(*pos + 2 > len)
				return 0;
			*pos += 2;
			return 1;
		}
		if((lab&0xc0) != 0)
			return 0; /* unknown label type */
		if(lab == 0) {
			(*pos)++;
			return 1;
		}
		*pos += (size_t)lab + 1;
	}
	return 0;
}

int
doh_subtract_age(uint8_t* pkt, size_t len, uint32_t age)
{
	/* RFC 8484 section 5.1: the TTLs of the answer MUST be decreased
	 * by the Age of the HTTP response. */
	size_t pos = LDNS_HEADER_SIZE;
	size_t i, num;
	if(len < LDNS_HEADER_SIZE)
		return 0;
	num = (size_t)LDNS_QDCOUNT(pkt);
	for(i=0; i<num; i++) {
		if(!doh_skip_name(pkt, len, &pos) || pos + 4 > len)
			return 0;
		pos += 4;
	}
	num = (size_t)LDNS_ANCOUNT(pkt) + (size_t)LDNS_NSCOUNT(pkt) +
		(size_t)LDNS_ARCOUNT(pkt);
	for(i=0; i<num; i++) {
		uint16_t type, rdlen;
		if(!doh_skip_name(pkt, len, &pos) || pos + 10 > len)
			return 0;
		type = sldns_read_uint16(pkt+pos);
		/* the OPT TTL field holds EDNS flags, not a TTL */
		if(type != LDNS_RR_TYPE_OPT) {
			uint32_t ttl = sldns_read_uint32(pkt+pos+4);
			ttl = (ttl > age)?ttl-age:0;
			sldns_write_uint32(pkt+pos+4, ttl);
		}
		rdlen = sldns_read_uint16(pkt+pos+8);
		pos += 10;
		if(pos + rdlen > len)
			return 0;
		pos += rdlen;
	}
	return 1;
}

/* With DoH the DNS ID is 0 (RFC 8484 section 4.1), so this is the check
 * that ties the answer to the query. The qname compare is case
 * insensitive; serviced_callbacks checks the 0x20 bits. */
int
doh_question_match(struct serviced_query* sq, uint8_t* pkt, size_t len)
{
	/* sq->qbuf is the query without the ID: flags, counts, qname,
	 * qtype, qclass */
	uint8_t* q = sq->qbuf + 10;
	size_t qlen = sq->qbuflen - 10;
	size_t pos = LDNS_HEADER_SIZE, i = 0;
	if(len < LDNS_HEADER_SIZE || LDNS_QDCOUNT(pkt) != 1)
		return 0;
	while(1) {
		uint8_t lab;
		size_t k;
		if(pos >= len || i >= qlen)
			return 0;
		lab = pkt[pos];
		/* a compression pointer cannot occur in the first name */
		if((lab&0xc0) != 0 || lab != q[i])
			return 0;
		if(pos + 1 + lab > len || i + 1 + lab > qlen)
			return 0;
		for(k=1; k<=(size_t)lab; k++) {
			if(tolower((unsigned char)pkt[pos+k]) !=
				tolower((unsigned char)q[i+k]))
				return 0;
		}
		pos += (size_t)lab + 1;
		i += (size_t)lab + 1;
		if(lab == 0)
			break;
	}
	/* qtype and qclass */
	if(pos + 4 > len || i + 4 != qlen)
		return 0;
	return memcmp(pkt+pos, q+i, 4) == 0;
}

/** link the doh query into the list of all live doh queries */
static void
doh_all_link(struct outside_network* outnet, struct doh_query* doh)
{
	doh->all_prev = NULL;
	doh->all_next = outnet->doh_all;
	if(outnet->doh_all)
		outnet->doh_all->all_prev = doh;
	outnet->doh_all = doh;
}

/** unlink the doh query from the list of all live doh queries */
static void
doh_all_unlink(struct outside_network* outnet, struct doh_query* doh)
{
	if(doh->all_prev)
		doh->all_prev->all_next = doh->all_next;
	else	outnet->doh_all = doh->all_next;
	if(doh->all_next)
		doh->all_next->all_prev = doh->all_prev;
	doh->all_prev = NULL;
	doh->all_next = NULL;
}

/** remove the doh query from its wait list, the outnet one or the one
 * of a pooled HTTP/2 connection */
static void
doh_wait_remove(struct outside_network* outnet, struct doh_query* doh)
{
	struct doh_query** first = &outnet->doh_wait_first;
	struct doh_query** last = &outnet->doh_wait_last;
	if(!doh->on_wait_list)
		return;
	if(doh->wait_h2) {
		first = &doh->wait_h2->w_first;
		last = &doh->wait_h2->w_last;
	}
	if(doh->wait_prev)
		doh->wait_prev->wait_next = doh->wait_next;
	else	*first = doh->wait_next;
	if(doh->wait_next)
		doh->wait_next->wait_prev = doh->wait_prev;
	else	*last = doh->wait_prev;
	doh->on_wait_list = 0;
	doh->wait_h2 = NULL;
	doh->wait_prev = NULL;
	doh->wait_next = NULL;
}

/** free the doh query and everything it holds; it must be detached from
 * its serviced query. Closes the connection, if any. */
static void
doh_query_free(struct doh_query* doh)
{
	struct outside_network* outnet = doh->outnet;
	log_assert(doh->sq == NULL);
	doh_wait_remove(outnet, doh);
	doh_all_unlink(outnet, doh);
	doh_done_unlink(outnet, doh);
#ifdef USE_DOH_UPSTREAM_H2
	if(doh->h2) {
		struct doh_h2_conn* hc = doh->h2;
		/* RST_STREAM(CANCEL) a submitted stream and send it; the
		 * connection stays for the other queries */
		doh_h2_detach(doh, 1);
		doh_h2_pump(hc);
	}
#endif
	if(doh->cp) {
		/* closes the fd, frees the SSL if the error path in netevent
		 * did not already do that */
		comm_point_delete(doh->cp);
		doh->cp = NULL;
		log_assert(outnet->doh_num_active > 0);
		outnet->doh_num_active--;
	}
	comm_timer_delete(doh->timer);
	comm_timer_delete(doh->connect_timer);
	comm_timer_delete(doh->fail_timer);
	sldns_buffer_free(doh->resp);
	sldns_buffer_free(doh->req);
	free(doh);
}

/** start the connection of a doh query, returns 0 on failure */
#ifdef USE_DNSTAP
/** log a DNS-over-HTTPS query to dnstap, as it is sent */
static void
doh_dnstap_query(struct doh_query* doh)
{
	struct outside_network* outnet = doh->outnet;
	struct serviced_query* sq = doh->sq;
	sldns_buffer tmp;
	if(!outnet->dtenv || !sq || !doh->pi ||
		!(outnet->dtenv->log_resolver_query_messages ||
		outnet->dtenv->log_forwarder_query_messages))
		return;
	sldns_buffer_init_frm_data(&tmp, doh->msg, doh->msglen);
	dt_msg_send_outside_query(outnet->dtenv, &sq->addr, &doh->pi->addr,
		comm_http, NULL, sq->zone, sq->zonelen, &tmp);
}

/** log a DNS-over-HTTPS response, in buf, to dnstap */
static void
doh_dnstap_response(struct doh_query* doh, struct serviced_query* sq,
	sldns_buffer* buf)
{
	struct outside_network* outnet = doh->outnet;
	if(!outnet->dtenv || !doh->pi ||
		!(outnet->dtenv->log_resolver_response_messages ||
		outnet->dtenv->log_forwarder_response_messages))
		return;
	log_addr(VERB_ALGO, "response from upstream", &sq->addr, sq->addrlen);
	log_addr(VERB_ALGO, "to local addr", &doh->pi->addr,
		doh->pi->addrlen);
	dt_msg_send_outside_response(outnet->dtenv, &sq->addr,
		&doh->pi->addr, comm_http, NULL, sq->zone, sq->zonelen,
		sq->qbuf, sq->qbuflen, &sq->last_sent_time, outnet->now_tv,
		buf);
}
#endif /* USE_DNSTAP */

static int
doh_start(struct doh_query* doh)
{
	struct outside_network* outnet = doh->outnet;
	struct serviced_query* sq = doh->sq;
	struct timeval now = *outnet->now_tv, tv;
	int remain, ctimeout;
	log_assert(sq && !doh->cp && !doh->on_wait_list);
	/* milliseconds left until the absolute deadline */
	remain = (int)(doh->deadline.tv_sec - now.tv_sec)*1000 +
		(int)(doh->deadline.tv_usec - now.tv_usec)/1000;
	if(remain <= 0)
		return 0;
	if(!doh->resp) {
		doh->resp = sldns_buffer_new(DOH_MAX_MESSAGE_SIZE);
		if(!doh->resp) {
			log_err("DNS-over-HTTPS: out of memory");
			return 0;
		}
	}
	sldns_buffer_clear(doh->resp);
	/* a query requeued from HTTP/2 may carry an earlier attempt's
	 * response state */
	doh->resp_overflow = 0;
	doh->ctype_ok = 0;
	doh->age = -1;
	/* the comm point inactivity timeout is re-armed at every step of
	 * the exchange, so it cannot be the deadline; our timers are */
	doh->cp = outnet_comm_point_for_http_req(outnet, outnet_doh_cb, doh,
		&sq->addr, sq->addrlen, remain, sq->tls_auth_name,
		sldns_buffer_begin(doh->req), sldns_buffer_limit(doh->req),
		&doh->pi);
	if(!doh->cp)
		return 0;
	/* strict HTTP/1.1 response checks for this comm point */
	doh->cp->http_doh = 1;
	doh->cp->http_doh_age = -1;
	outnet->doh_num_active++;
#ifdef USE_DNSTAP
	doh_dnstap_query(doh);
#endif
	/* measure the round trip from the connection start, not from the
	 * time it went on the wait list */
	sq->last_sent_time = now;
	/* connect deadline: TCP connect plus TLS handshake */
	ctimeout = outnet->https_upstream_connect_timeout;
	if(ctimeout > remain)
		ctimeout = remain;
	tv.tv_sec = ctimeout/1000;
	tv.tv_usec = (ctimeout%1000)*1000;
	comm_timer_set(doh->connect_timer, &tv);
	if(verbosity >= VERB_QUERY) {
		char a[128];
		addr_to_str(&sq->addr, sq->addrlen, a, sizeof(a));
		verbose(VERB_QUERY, "DNS-over-HTTPS POST https://%s%s to "
			"%s port %d (%d active, deadline %d msec)",
			sq->tls_auth_name, sq->https_path, a,
			(int)ntohs(((struct sockaddr_in*)&sq->addr)->sin_port),
			(int)outnet->doh_num_active, remain);
	}
	return 1;
}

/** start queries from the wait list while there are free slots */
static void
doh_start_next(struct outside_network* outnet)
{
	/* it runs from doh_start_timer, and a start failure is reported
	 * from a timer; so this does not recurse into the mesh */
	struct doh_query* doh, *next;
	if(outnet->doh_in_start_next || outnet->want_to_quit)
		return;
	outnet->doh_in_start_next = 1;
#ifdef USE_DOH_UPSTREAM_H2
	/* first the queries that wait for a stream, they need no slot */
	doh_h2_start_waiters(outnet);
#endif
	/* in order; a query whose server has a pooled HTTP/2 connection
	 * needs no slot, so it does not wait behind the others */
	for(doh = outnet->doh_wait_first; doh; doh = next) {
		next = doh->wait_next;
		if(!doh_can_start(outnet, doh))
			continue;
		doh_wait_remove(outnet, doh);
		if(!doh_dispatch(doh, 1)) {
			struct timeval tv;
			memset(&tv, 0, sizeof(tv));
			comm_timer_set(doh->fail_timer, &tv);
		}
	}
	outnet->doh_in_start_next = 0;
}

/** a slot may have become free: start the waiting queries from a zero
 * delay timer, not right away. A batch of cancellations in one event,
 * mesh_delete_all from flush_requestlist or fast_reload for example,
 * then completes before any waiter starts, instead of connecting for
 * waiters that are deleted a moment later. */
static void
doh_schedule_start(struct outside_network* outnet)
{
	struct timeval tv;
	if(!outnet->doh_wait_first || outnet->want_to_quit ||
		outnet->doh_num_active >= outnet->num_tcp)
		return;
	memset(&tv, 0, sizeof(tv));
	comm_timer_set(outnet->doh_start_timer, &tv);
}

void
doh_start_timer_cb(void* arg)
{
	doh_start_next((struct outside_network*)arg);
}

static void
doh_query_delete(struct doh_query* doh)
{
	struct outside_network* outnet = doh->outnet;
	doh_query_free(doh);
	doh_schedule_start(outnet);
}

static void
doh_pool_delete(struct outside_network* outnet)
{
#ifdef USE_DOH_UPSTREAM_H2
	struct doh_h2_conn* hc;
	/* no I/O and no stream resets on the way down: mark every HTTP/2
	 * connection dead first, the queries are then freed without
	 * touching nghttp2 */
	for(hc = outnet->doh_h2_all; hc; hc = hc->all_next) {
		if(hc->in_tree) {
			(void)rbtree_delete(outnet->doh_h2_pool, &hc->key);
			hc->in_tree = 0;
		}
		hc->state = doh_h2_dead;
	}
#endif
	while(outnet->doh_all) {
		struct doh_query* doh = outnet->doh_all;
		if(doh->sq) {
			/* the sq is freed later by serviced_node_del or
			 * serviced_delete; it must not point to freed memory */
			doh->sq->pending = NULL;
			doh->sq = NULL;
		}
		doh_query_free(doh);
	}
#ifdef USE_DOH_UPSTREAM_H2
	/* closes the sockets and frees the slots */
	while(outnet->doh_h2_all)
		doh_h2_conn_free(outnet->doh_h2_all);
	if(outnet->doh_h1_only) {
		traverse_postorder(outnet->doh_h1_only, doh_h1_only_node_del,
			NULL);
		rbtree_init(outnet->doh_h1_only, doh_h2_key_cmp);
	}
#endif
	log_assert(outnet->doh_done_first == NULL);
	log_assert(outnet->doh_wait_first == NULL);
	log_assert(outnet->doh_num_active == 0);
}

/** check the response and put the DNS message in c->buffer.
 * returns NETEVENT_NOERROR or NETEVENT_CLOSED. */
static int
doh_check_response(struct doh_query* doh, struct serviced_query* sq,
	struct comm_point* c)
{
	/* an HTTP/2 response without a body has no buffer */
	uint8_t* pkt = doh->resp?sldns_buffer_begin(doh->resp):NULL;
	size_t len = doh->resp?sldns_buffer_limit(doh->resp):0;
	if(!doh->ctype_ok) {
		/* RFC 8484 section 6: application/dns-message */
		log_addr(VERB_QUERY, "DNS-over-HTTPS: response Content-Type "
			"is not application/dns-message from", &sq->addr,
			sq->addrlen);
		return NETEVENT_CLOSED;
	}
	if(doh->resp_overflow || len < LDNS_HEADER_SIZE ||
		len > DOH_MAX_MESSAGE_SIZE) {
		log_addr(VERB_QUERY, "DNS-over-HTTPS: response body length "
			"out of range (12..65535) from", &sq->addr,
			sq->addrlen);
		return NETEVENT_CLOSED;
	}
	if(!doh_question_match(sq, pkt, len)) {
		log_addr(VERB_QUERY, "DNS-over-HTTPS: response question "
			"does not match the query, from", &sq->addr,
			sq->addrlen);
		return NETEVENT_CLOSED;
	}
	if(doh->age > 0) {
		uint32_t age = (doh->age > (long long)0xffffffff)?
			0xffffffff:(uint32_t)doh->age;
		if(!doh_subtract_age(pkt, len, age)) {
			log_addr(VERB_QUERY, "DNS-over-HTTPS: malformed "
				"response from", &sq->addr, sq->addrlen);
			return NETEVENT_CLOSED;
		}
	}
	if(len > sldns_buffer_capacity(c->buffer)) {
		verbose(VERB_QUERY, "DNS-over-HTTPS: response of %d bytes "
			"exceeds msg-buffer-size", (int)len);
		return NETEVENT_CLOSED;
	}
	/* the callbacks read the DNS message from c->buffer */
	sldns_buffer_clear(c->buffer);
	sldns_buffer_write(c->buffer, pkt, len);
	sldns_buffer_flip(c->buffer);
	return NETEVENT_NOERROR;
}

/** finish a doh query with the result; the order of the steps matters */
static void
doh_finish(struct doh_query* doh, int error)
{
	struct outside_network* outnet = doh->outnet;
	struct serviced_query* sq = doh->sq;
	struct comm_point* c = doh->cp;
	/* 1. disable the timers, detach the serviced query. sq->pending
	 * must be NULL before serviced_tcp_callback: with USE_DNSTAP that
	 * function casts sq->pending to a struct waiting_tcp* first, so
	 * the dnstap response is logged here and not there. */
	comm_timer_disable(doh->timer);
	comm_timer_disable(doh->connect_timer);
	comm_timer_disable(doh->fail_timer);
	doh->sq = NULL;
	if(sq) {
		sq->pending = NULL;
		/* 2. validate the response */
		if(error == NETEVENT_NOERROR) {
			/* HTTP/2 answers have no comm point of their own */
			if(!c)
				c = outnet->doh_carrier;
			error = doh_check_response(doh, sq, c);
#ifdef USE_DNSTAP
			if(error == NETEVENT_NOERROR)
				doh_dnstap_response(doh, sq, c->buffer);
#endif
		}
		if(error != NETEVENT_NOERROR)
			log_addr(VERB_QUERY, "DNS-over-HTTPS query failed for",
				&sq->addr, sq->addrlen);
		/* 3. infra RTT update and the callbacks. The DOH status
		 * skips the TCP EDNS fallback branches. c may be NULL on
		 * errors; on errors the comm point is already closed. */
		(void)serviced_tcp_callback(c, sq, error, NULL);
		/* 4. never touch sq again */
	}
	/* 4. delete the comm point and timers, free, start the next */
	doh_query_free(doh);
	doh_schedule_start(outnet);
}

int
outnet_doh_cb(struct comm_point* c, void* arg, int error,
	struct comm_reply* ATTR_UNUSED(rep))
{
	struct doh_query* doh = (struct doh_query*)arg;
	log_assert(doh->cp == c);
	if(error == NETEVENT_NOERROR) {
		/* a segment of the body; append it, then the http reader
		 * wants c->buffer cleared */
		size_t n = sldns_buffer_limit(c->buffer);
		if(n > sldns_buffer_remaining(doh->resp)) {
			/* a chunked body over the limit: stop reading it
			 * now, as the HTTP/2 path cancels the stream.
			 * The comm point is not deleted inside its own
			 * callback, the fail timer finishes the query. */
			if(!doh->resp_overflow) {
				struct timeval tv;
				if(doh->sq)
					log_addr(VERB_QUERY, "DNS-over-HTTPS: "
						"response body over 65535 "
						"bytes, abort, from",
						&doh->sq->addr,
						doh->sq->addrlen);
				comm_point_stop_listening(c);
				memset(&tv, 0, sizeof(tv));
				comm_timer_set(doh->fail_timer, &tv);
			}
			doh->resp_overflow = 1;
		} else	sldns_buffer_write(doh->resp,
				sldns_buffer_begin(c->buffer), n);
		sldns_buffer_clear(c->buffer);
		return 0;
	}
	if(error == NETEVENT_DONE) {
		/* the last segment; with Content-Length, take no more than
		 * the bytes that are still expected */
		size_t n = sldns_buffer_limit(c->buffer);
		if(!c->http_is_chunked && n > c->tcp_byte_count)
			n = c->tcp_byte_count;
		if(n > sldns_buffer_remaining(doh->resp))
			doh->resp_overflow = 1;
		else if(n > 0)
			sldns_buffer_write(doh->resp,
				sldns_buffer_begin(c->buffer), n);
		sldns_buffer_flip(doh->resp);
		doh->ctype_ok = c->http_doh_ctype_ok;
		doh->age = c->http_doh_age;
		/* doh_finish deletes c; the http reader returns right after
		 * this callback, as for the auth-zone http transfers */
		doh_finish(doh, NETEVENT_NOERROR);
		return 0;
	}
	/* NETEVENT_CLOSED or NETEVENT_TIMEOUT; netevent has already
	 * closed the connection and freed c->ssl, do not touch them */
	doh_finish(doh, (error == NETEVENT_TIMEOUT)?NETEVENT_TIMEOUT:
		NETEVENT_CLOSED);
	return 0;
}

void
doh_timer_cb(void* arg)
{
	struct doh_query* doh = (struct doh_query*)arg;
	if(doh->sq)
		log_addr(VERB_QUERY, "DNS-over-HTTPS query deadline passed "
			"for", &doh->sq->addr, doh->sq->addrlen);
#ifdef USE_DOH_UPSTREAM_H2
	if(doh->h2) {
		struct doh_h2_conn* hc = doh->h2;
		/* if nothing came back since the request went out, it is
		 * a slow answer or a silent connection; a PING tells
		 * which (doh_h2_ping_timer_cb). The deadline is RTO based
		 * and the RTO of a reused connection is low, so a slow
		 * answer on a quiet connection is common and is not a
		 * reason to close the connection */
		int silent = (doh->h2_sent &&
			hc->frames_in == doh->frames_at_send);
		/* cancel only this stream; the iterator tries again */
		if(verbosity >= VERB_QUERY) {
			char m[96];
			snprintf(m, sizeof(m), "deadline, cancel stream %d "
				"(%s)", (int)doh->stream_id, doh->h2_sent?
				(!silent?"sent, connection alive":"sent, "
				"nothing received since"):(doh->stream_id?
				"submitted, not sent":"waits for the "
				"connection"));
			doh_h2_log(VERB_QUERY, hc, m);
		}
		doh_h2_detach(doh, 1);
		if(silent)
			doh_h2_ping(hc);
		doh_h2_pump(hc);
	}
#endif
	doh_finish(doh, NETEVENT_TIMEOUT);
}

void
doh_connect_timer_cb(void* arg)
{
	struct doh_query* doh = (struct doh_query*)arg;
	struct comm_point* c = doh->cp;
	/* the connect and handshake are done once request bytes have been
	 * written, or when the TCP connect has completed and the TLS
	 * handshake is past its read and write steps (a full socket send
	 * buffer can hold up the first request bytes after that) */
	if(!c || c->tcp_is_reading || sldns_buffer_position(c->buffer) > 0)
		return;
	if(!c->tcp_check_nb_connect && c->ssl &&
		c->ssl_shake_state != comm_ssl_shake_read &&
		c->ssl_shake_state != comm_ssl_shake_write)
		return;
	if(doh->sq)
		log_addr(VERB_QUERY, "DNS-over-HTTPS connect and TLS "
			"handshake timed out for", &doh->sq->addr,
			doh->sq->addrlen);
	doh_finish(doh, NETEVENT_TIMEOUT);
}

void
doh_fail_timer_cb(void* arg)
{
	struct doh_query* doh = (struct doh_query*)arg;
	doh_finish(doh, NETEVENT_CLOSED);
}

/*
 * DNS-over-HTTPS upstream, the HTTP/2 path, with connection reuse.
 * Queries to the same server (address with port, tls auth name) share
 * one pooled TLS connection; each query is an HTTP/2 stream, matched by
 * its stream user data, never by the DNS ID. The connection offers ALPN
 * "h2" and "http/1.1"; a server that does not pick h2 is remembered as
 * h1-only for DOH_H1_ONLY_SECS and its queries take the HTTP/1.1 path.
 *
 * Behaviour, on both paths unless noted: interim 1xx responses are
 * skipped; the final response needs a 2xx status, Content-Type
 * application/dns-message, a body of 12 to 65535 bytes and the question
 * of the query; the TTLs are decreased by the Age header. A body that
 * grows beyond 65535 bytes fails the query at once (RST_STREAM CANCEL on
 * HTTP/2). On HTTP/2, which needs TLS 1.2 or later (RFC 9113 section
 * 9.2): a query that passes its deadline cancels only its stream; if
 * nothing came back on the connection since that query was sent, a PING
 * is sent, and without any frame back within the connect timeout (at
 * least 1 second) the connection is closed and its queries fail. After
 * a GOAWAY the connection takes no new streams; the streams the server
 * did not process, and the requests still queued on it, go once more on
 * a new connection; a query is attached to at most DOH_H2_MAX_TRIES
 * connections. An idle connection is closed to free a slot for
 * waiting queries.
 *
 * Limits on HTTP/2: a connection takes at most DOH_H2_MAX_STREAMS
 * queries, fewer if the server's MAX_CONCURRENT_STREAMS is lower; more
 * queries wait for a stream on the wait list of the connection, apart
 * from the queries that wait for a slot. At DOH_H2_MAX_STREAMS a new
 * connection takes its place in the pool if a slot is free, up to
 * DOH_H2_MAX_CONNS open connections to one server. A query holds a
 * response buffer only once the body arrives, and the buffers of the
 * queries on one connection hold at most DOH_H2_RESP_MAX bytes; a body
 * that does not fit fails its query. nghttp2 may allocate at most
 * DOH_H2_MEM_MAX bytes per connection, and output that the server does
 * not take for the connect timeout (at least 1 second) closes the
 * connection. So the memory of HTTP/2 is bounded by outgoing-num-tcp,
 * the number of connections, as for HTTP/1.1.
 *
 * The I/O is done here on a raw comm point with nghttp2 in memory mode
 * (mem_recv2/mem_send2); netevent's http2 code is server code and not
 * used. nghttp2 callbacks only record state: finished queries go on the
 * outnet done list and are delivered from a zero delay timer, and a dead
 * connection is freed from that timer too, so the mesh is never entered
 * from inside an nghttp2 callback and nothing is freed under it.
 */

#ifdef USE_DOH_UPSTREAM_H2
/** a query is attached to at most this many HTTP/2 connections; then it
 * is not sent again (after REFUSED_STREAM, GOAWAY, a drain or the h1
 * fallback) but fails. A server that refuses every request before it
 * reads it, GOAWAY(0) right after the handshake, cannot make the query
 * reconnect until its deadline. */
#define DOH_H2_MAX_TRIES 3

/** done list: link a finished query, delivered by doh_done_timer. With
 * requeue it is dispatched again, unless it has used up its tries */
static void
doh_done_add(struct outside_network* outnet, struct doh_query* doh,
	int error, int requeue)
{
	struct timeval tv;
	log_assert(!doh->on_done_list && !doh->on_wait_list && !doh->cp &&
		!doh->h2);
	if(requeue && doh->h2_tries >= DOH_H2_MAX_TRIES) {
		if(doh->sq && verbosity >= VERB_QUERY) {
			char m[96];
			snprintf(m, sizeof(m), "DNS-over-HTTPS: query was on "
				"%d connections and not answered, fail it, to",
				doh->h2_tries);
			log_addr(VERB_QUERY, m, &doh->sq->addr,
				doh->sq->addrlen);
		}
		requeue = 0;
		error = NETEVENT_CLOSED;
	}
	if(requeue) {
		/* it holds only its request while it waits again */
		sldns_buffer_free(doh->resp);
		doh->resp = NULL;
	}
	doh->on_done_list = 1;
	doh->done_error = error;
	doh->done_requeue = requeue;
	/* a finished query is delivered with its own result; a requeued
	 * one keeps its deadline */
	if(!requeue)
		comm_timer_disable(doh->timer);
	doh->done_next = NULL;
	doh->done_prev = outnet->doh_done_last;
	if(outnet->doh_done_last)
		outnet->doh_done_last->done_next = doh;
	else	outnet->doh_done_first = doh;
	outnet->doh_done_last = doh;
	memset(&tv, 0, sizeof(tv));
	comm_timer_set(outnet->doh_done_timer, &tv);
}
#endif /* USE_DOH_UPSTREAM_H2 */

/** done list: unlink the query */
static void
doh_done_unlink(struct outside_network* outnet, struct doh_query* doh)
{
	if(!doh->on_done_list)
		return;
	if(doh->done_prev)
		doh->done_prev->done_next = doh->done_next;
	else	outnet->doh_done_first = doh->done_next;
	if(doh->done_next)
		doh->done_next->done_prev = doh->done_prev;
	else	outnet->doh_done_last = doh->done_prev;
	doh->done_prev = NULL;
	doh->done_next = NULL;
	doh->on_done_list = 0;
}

/** put a query on the wait list for a free DoH slot, FIFO */
static void
doh_wait_add(struct outside_network* outnet, struct doh_query* doh)
{
	verbose(VERB_ALGO, "DNS-over-HTTPS: no free slot (of %d), query "
		"waits", (int)outnet->num_tcp);
	doh->on_wait_list = 1;
	doh->wait_h2 = NULL;
	doh->wait_next = NULL;
	doh->wait_prev = outnet->doh_wait_last;
	if(outnet->doh_wait_last)
		outnet->doh_wait_last->wait_next = doh;
	else	outnet->doh_wait_first = doh;
	outnet->doh_wait_last = doh;
}

void
doh_test_wait_add(struct outside_network* outnet, struct doh_query* doh)
{
	doh_wait_add(outnet, doh);
}

void
doh_test_wait_remove(struct outside_network* outnet, struct doh_query* doh)
{
	doh_wait_remove(outnet, doh);
}

int
doh_h2_key_cmp(const void* key1, const void* key2)
{
	struct doh_h2_key* k1 = (struct doh_h2_key*)key1;
	struct doh_h2_key* k2 = (struct doh_h2_key*)key2;
	int r = sockaddr_cmp(&k1->addr, k1->addrlen, &k2->addr, k2->addrlen);
	if(r != 0)
		return r;
	return strcmp(k1->tls_auth_name, k2->tls_auth_name);
}

#ifdef USE_DOH_UPSTREAM_H2
/** how long a server that did not negotiate h2 is used with HTTP/1.1
 * before h2 is offered again, in seconds */
#define DOH_H1_ONLY_SECS 600
/** no new streams on a connection past this stream id; the largest is
 * 2^31-1, RFC 9113 section 5.1.1 */
#define DOH_H2_LAST_STREAM_ID 0x7fffff00u
/** stop filling the output buffer from nghttp2 at this many bytes */
#define DOH_H2_OUT_FILL 65536
/** largest response header list on a stream, all its header blocks,
 * counted as for SETTINGS_MAX_HEADER_LIST_SIZE (RFC 9113 section 6.5.2,
 * name and value plus 32 per field). nghttp2 does not enforce the
 * setting on what it receives, doh_h2_on_header does */
#define DOH_H2_MAX_HEADER_LIST 65536
/** most queries attached to one connection, also when the server allows
 * more streams; at this many, more queries open another connection if a
 * slot is free, else they wait */
#define DOH_H2_MAX_STREAMS 100
/** most open connections to one server that a full connection makes:
 * one server cannot take every slot */
#define DOH_H2_MAX_CONNS 2
/** most bytes of response buffers of the queries attached to one
 * connection; a typical answer takes the first DOH_H2_RESP_START */
#define DOH_H2_RESP_MAX (1024*1024)
/** most bytes nghttp2 may allocate for one connection. Above it the
 * allocation fails, nghttp2 gives NGHTTP2_ERR_NOMEM and the connection
 * dies. A busy connection uses well below 100 KiB; requests that queue
 * up because the server does not read are what grows */
#define DOH_H2_MEM_MAX (1024*1024)
/** first size of the HTTP/2 response buffer; it doubles as the body
 * grows, up to DOH_MAX_MESSAGE_SIZE */
#define DOH_H2_RESP_START 2048
/** most CONTINUATION frames after a HEADERS or PUSH_PROMISE, as the
 * max_continuations default of nghttp2 1.61.0; counted here for every
 * nghttp2 version, also for a header block that nghttp2 ignores */
#define DOH_H2_MAX_CONTINUATIONS 8

static int setup_comm_ssl(struct comm_point* cp,
	struct outside_network* outnet, int fd, char* host);
static int doh_dispatch(struct doh_query* doh, int from_wait);
static void doh_h2_pump(struct doh_h2_conn* hc);

/** make the lookup key for the server of a serviced query */
static void
doh_h2_key_set(struct doh_h2_key* k, struct serviced_query* sq)
{
	memset(k, 0, sizeof(*k));
	memcpy(&k->addr, &sq->addr, sq->addrlen);
	k->addrlen = sq->addrlen;
	k->tls_auth_name = sq->tls_auth_name;
}

/** true if the server did not negotiate h2 recently; expired entries
 * are removed, and the server is then probed with h2 again */
static int
doh_h1_only_check(struct outside_network* outnet, struct serviced_query* sq)
{
	struct doh_h2_key k;
	struct doh_h1_only* e;
	doh_h2_key_set(&k, sq);
	e = (struct doh_h1_only*)rbtree_search(outnet->doh_h1_only, &k);
	if(!e)
		return 0;
	if(e->until > *outnet->now_secs)
		return 1;
	log_addr(VERB_QUERY, "DNS-over-HTTPS: h1-only mark expired, offer h2 "
		"again to", &sq->addr, sq->addrlen);
	(void)rbtree_delete(outnet->doh_h1_only, &e->key);
	free(e->key.tls_auth_name);
	free(e);
	return 0;
}

/** remember the server of the connection as h1-only */
static void
doh_h1_only_set(struct doh_h2_conn* hc)
{
	struct outside_network* outnet = hc->outnet;
	struct doh_h1_only* e = (struct doh_h1_only*)rbtree_search(
		outnet->doh_h1_only, &hc->key);
	if(!e) {
		e = (struct doh_h1_only*)calloc(1, sizeof(*e));
		if(!e)
			return; /* then h2 is offered again next time */
		e->key = hc->key;
		e->key.tls_auth_name = strdup(hc->key.tls_auth_name);
		if(!e->key.tls_auth_name) {
			free(e);
			return;
		}
		e->node.key = &e->key;
		(void)rbtree_insert(outnet->doh_h1_only, &e->node);
	}
	e->until = *outnet->now_secs + DOH_H1_ONLY_SECS;
}

/** the pooled connection for the server of a serviced query, or NULL */
static struct doh_h2_conn*
doh_h2_pool_find(struct outside_network* outnet, struct serviced_query* sq)
{
	struct doh_h2_key k;
	doh_h2_key_set(&k, sq);
	return (struct doh_h2_conn*)rbtree_search(outnet->doh_h2_pool, &k);
}

/** log a message with the connection's server */
static void
doh_h2_log(enum verbosity_value v, struct doh_h2_conn* hc, const char* msg)
{
	char a[128];
	if(verbosity < v)
		return;
	addr_to_str(&hc->key.addr, hc->key.addrlen, a, sizeof(a));
	verbose(v, "DNS-over-HTTPS h2 %s port %d (%s): %s", a,
		(int)ntohs(((struct sockaddr_in*)&hc->key.addr)->sin_port),
		hc->key.tls_auth_name, msg);
}

/** take the connection out of the pool, so it gets no new queries */
static void doh_h2_start_soon(struct outside_network* outnet);

static void
doh_h2_pool_remove(struct doh_h2_conn* hc)
{
	struct outside_network* outnet = hc->outnet;
	if(!hc->in_tree)
		return;
	(void)rbtree_delete(outnet->doh_h2_pool, &hc->key);
	hc->in_tree = 0;
	if(!hc->w_first)
		return;
	/* the queries that wait for a stream on it go, in order, to the
	 * front of the outnet wait list; the start run dispatches them
	 * again, to a new connection or a slot */
	while(hc->w_last) {
		struct doh_query* doh = hc->w_last;
		doh_wait_remove(outnet, doh);
		doh->on_wait_list = 1;
		doh->wait_prev = NULL;
		doh->wait_next = outnet->doh_wait_first;
		if(outnet->doh_wait_first)
			outnet->doh_wait_first->wait_prev = doh;
		else	outnet->doh_wait_last = doh;
		outnet->doh_wait_first = doh;
	}
	doh_h2_start_soon(outnet);
}

/** true if the connection takes another query: fewer attached than the
 * server's MAX_CONCURRENT_STREAMS, once its SETTINGS are known, and
 * than DOH_H2_MAX_STREAMS. Queries above the server's limit would only
 * wait in the nghttp2 queue, each holding memory there. */
static int
doh_h2_has_room(struct doh_h2_conn* hc)
{
	uint32_t m = DOH_H2_MAX_STREAMS;
	if(hc->session && hc->settings_in) {
		uint32_t r = nghttp2_session_get_remote_settings(hc->session,
			NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS);
		if(r < m)
			m = r;
	}
	return (uint32_t)hc->num_queries < m;
}

/** true if a query waits for a stream on this pooled connection, which
 * has room for it: it attaches at the next start run, so the connection
 * must not be closed to free a slot */
static int
doh_h2_has_waiter(struct doh_h2_conn* hc)
{
	return hc->in_tree && hc->w_first && doh_h2_has_room(hc);
}

/** run the start timer, also without a free slot; doh_schedule_start
 * only runs it for a free slot. Safe inside nghttp2 callbacks, it only
 * sets a timer. */
static void
doh_h2_start_soon(struct outside_network* outnet)
{
	struct timeval tv;
	if(outnet->want_to_quit || !outnet->doh_start_timer)
		return;
	memset(&tv, 0, sizeof(tv));
	comm_timer_set(outnet->doh_start_timer, &tv);
}

/** the pooled connection may have room again: the queries that wait for
 * a stream on it attach from the start timer */
static void
doh_h2_room_freed(struct doh_h2_conn* hc)
{
	if(doh_h2_has_waiter(hc))
		doh_h2_start_soon(hc->outnet);
}

static void
doh_h2_start_waiters(struct outside_network* outnet)
{
	/* the connections are kept until the done timer frees the dead
	 * ones, so the walk is safe; an attach that kills its connection
	 * moves the waiters of it to the outnet list (doh_h2_pool_remove).
	 * At most one connection per slot is in the pool. */
	struct doh_h2_conn* hc;
	for(hc = outnet->doh_h2_all; hc; hc = hc->all_next) {
		while(doh_h2_has_waiter(hc)) {
			struct doh_query* doh = hc->w_first;
			doh_wait_remove(outnet, doh);
			if(!doh_dispatch(doh, 1)) {
				struct timeval tv;
				memset(&tv, 0, sizeof(tv));
				comm_timer_set(doh->fail_timer, &tv);
			}
		}
	}
}

/** put a query on the wait list of the pooled connection hc, FIFO; it
 * waits for a stream there */
static void
doh_h2_wait_add(struct doh_h2_conn* hc, struct doh_query* doh)
{
	log_assert(hc->in_tree && !doh->on_wait_list);
	doh_h2_log(VERB_ALGO, hc, "no free stream, query waits");
	doh->on_wait_list = 1;
	doh->wait_h2 = hc;
	doh->wait_next = NULL;
	doh->wait_prev = hc->w_last;
	if(hc->w_last)
		hc->w_last->wait_next = doh;
	else	hc->w_first = doh;
	hc->w_last = doh;
}

/** unlink a query from its connection. With rst, a submitted stream is
 * reset with CANCEL. nghttp2 gets no more callbacks for it in any case:
 * when nghttp2 does not clear the stream's user data, the connection is
 * marked and dies before nghttp2 runs again (doh_h2_stale_kill).
 * Not inside nghttp2 callbacks with rst. */
static void
doh_h2_detach(struct doh_query* doh, int rst)
{
	struct doh_h2_conn* hc = doh->h2;
	if(!hc)
		return;
	if(doh->h2_prev)
		doh->h2_prev->h2_next = doh->h2_next;
	else	hc->q_first = doh->h2_next;
	if(doh->h2_next)
		doh->h2_next->h2_prev = doh->h2_prev;
	else	hc->q_last = doh->h2_prev;
	doh->h2_prev = NULL;
	doh->h2_next = NULL;
	hc->num_queries--;
	if(doh->stream_id > 0 && hc->session && hc->state != doh_h2_dead) {
		if(rst)
			(void)nghttp2_submit_rst_stream(hc->session,
				NGHTTP2_FLAG_NONE, doh->stream_id,
				NGHTTP2_CANCEL);
		/* fails for a stream that nghttp2 no longer knows, which
		 * then gets no callbacks; but also, before nghttp2 1.33.0,
		 * for a request that waits in its queue, which keeps the
		 * pointer. The query may be freed after this, so either
		 * way nghttp2 must not run again on this session. */
		if(nghttp2_session_set_stream_user_data(hc->session,
			doh->stream_id, NULL) != 0)
			hc->user_data_stale = 1;
	}
	/* its response buffer, if any, is no longer the connection's */
	log_assert(hc->resp_mem >= doh->h2_resp_mem);
	hc->resp_mem -= doh->h2_resp_mem;
	doh->h2_resp_mem = 0;
	doh->h2 = NULL;
	doh->stream_id = 0;
	doh->h2_sent = 0;
	doh_h2_room_freed(hc);
}

/** the connection is dead: out of the pool, no more I/O, every query on
 * it is finished with error. Freed later by doh_done_timer. Not inside
 * nghttp2 callbacks. */
static void
doh_h2_kill(struct doh_h2_conn* hc, int error)
{
	struct outside_network* outnet = hc->outnet;
	struct timeval tv;
	if(hc->state == doh_h2_dead)
		return;
	doh_h2_pool_remove(hc);
	hc->state = doh_h2_dead;
	if(hc->cp)
		comm_point_stop_listening(hc->cp);
	comm_timer_disable(hc->connect_timer);
	comm_timer_disable(hc->idle_timer);
	comm_timer_disable(hc->read_timer);
	comm_timer_disable(hc->ping_timer);
	comm_timer_disable(hc->write_timer);
	while(hc->q_first) {
		struct doh_query* doh = hc->q_first;
		doh_h2_detach(doh, 0);
		doh_done_add(outnet, doh, error, 0);
	}
	/* the done timer frees the connection */
	memset(&tv, 0, sizeof(tv));
	comm_timer_set(outnet->doh_done_timer, &tv);
}

/** if nghttp2 may still hold a detached query (user_data_stale), or
 * an nghttp2 allocation was refused at the memory cap (mem_over), kill
 * the connection, with no more nghttp2 calls that can run callbacks;
 * nghttp2_session_del, later, runs none. An nghttp2 call that ignored
 * the refusal (a submit whose result is not checked) is caught here
 * too. Returns 1 if the connection is dead. Not inside nghttp2
 * callbacks. */
static int
doh_h2_stale_kill(struct doh_h2_conn* hc)
{
	if(hc->state == doh_h2_dead)
		return 1;
	if(hc->mem_over) {
		if(verbosity >= VERB_QUERY) {
			char m[96];
			snprintf(m, sizeof(m), "nghttp2 memory over %d bytes, "
				"close", (int)DOH_H2_MEM_MAX);
			doh_h2_log(VERB_QUERY, hc, m);
		}
		doh_h2_kill(hc, NETEVENT_CLOSED);
		return 1;
	}
	if(!hc->user_data_stale)
		return 0;
	doh_h2_log(VERB_QUERY, hc, "nghttp2 did not clear the user data of "
		"a cancelled stream, close");
	doh_h2_kill(hc, NETEVENT_CLOSED);
	return 1;
}

/** close and free the connection; it must have no queries */
static void
doh_h2_conn_free(struct doh_h2_conn* hc)
{
	struct outside_network* outnet = hc->outnet;
	log_assert(hc->num_queries == 0 && hc->q_first == NULL);
	doh_h2_pool_remove(hc);
	log_assert(hc->w_first == NULL && hc->resp_mem == 0);
	if(hc->all_prev)
		hc->all_prev->all_next = hc->all_next;
	else	outnet->doh_h2_all = hc->all_next;
	if(hc->all_next)
		hc->all_next->all_prev = hc->all_prev;
	/* nghttp2 allocates through hc, delete the session first */
	if(hc->session)
		nghttp2_session_del(hc->session);
	if(hc->ssl) {
		/* close_notify only on a connection that was up; not after
		 * a fatal SSL error, and leave no errors in the queue */
		if(hc->session && !hc->ssl_fatal)
			(void)SSL_shutdown((SSL*)hc->ssl);
		ERR_clear_error();
		SSL_free((SSL*)hc->ssl);
	}
	/* a raw comm point does not close the fd */
	comm_point_delete(hc->cp);
	if(hc->fd != -1) {
		sock_close(hc->fd);
		/* the connection held one of the DoH slots */
		log_assert(outnet->doh_num_active > 0);
		outnet->doh_num_active--;
	}
	comm_timer_delete(hc->connect_timer);
	comm_timer_delete(hc->idle_timer);
	comm_timer_delete(hc->read_timer);
	comm_timer_delete(hc->ping_timer);
	comm_timer_delete(hc->write_timer);
	free(hc->outbuf);
	free(hc->key.tls_auth_name);
	free(hc);
}

/** free the dead connections; returns true if one was freed */
static int
doh_h2_free_dead(struct outside_network* outnet)
{
	struct doh_h2_conn* hc = outnet->doh_h2_all, *next;
	int freed = 0;
	while(hc) {
		next = hc->all_next;
		if(hc->state == doh_h2_dead) {
			doh_h2_conn_free(hc);
			freed = 1;
		}
		hc = next;
	}
	return freed;
}

/** no new streams on the connection; it closes after its last stream */
static void
doh_h2_drain(struct doh_h2_conn* hc, const char* why)
{
	if(hc->state != doh_h2_open)
		return;
	doh_h2_log(VERB_QUERY, hc, why);
	/* the queries that wait for a stream on it go to a new one */
	doh_h2_pool_remove(hc);
	hc->state = doh_h2_draining;
}

/* ---- nghttp2 memory, counted for outnet_get_mem, and capped at
 * DOH_H2_MEM_MAX per connection ---- */

/** header in front of the nghttp2 allocations, keeps the size */
#define DOH_H2_MEMHDR 16

/** true if the connection may add more bytes of nghttp2 memory;
 * else it is marked, it dies before nghttp2 runs again. The caller
 * then returns NULL: nghttp2 gives NGHTTP2_ERR_NOMEM, fatal for the
 * session in mem_recv and mem_send. Inside nghttp2, so no kill here */
static int
doh_h2_mem_ok(struct doh_h2_conn* hc, size_t add)
{
	if(hc->mem <= DOH_H2_MEM_MAX && add <= DOH_H2_MEM_MAX - hc->mem)
		return 1;
	hc->mem_over = 1;
	return 0;
}

static void*
doh_h2_malloc(size_t size, void* mud)
{
	uint8_t* p;
	if(size > ((size_t)-1) - DOH_H2_MEMHDR)
		return NULL;
	if(!doh_h2_mem_ok((struct doh_h2_conn*)mud, size))
		return NULL;
	p = (uint8_t*)malloc(size + DOH_H2_MEMHDR);
	if(!p)
		return NULL;
	memcpy(p, &size, sizeof(size));
	((struct doh_h2_conn*)mud)->mem += size;
	return p + DOH_H2_MEMHDR;
}

static void
doh_h2_free(void* ptr, void* mud)
{
	uint8_t* p;
	size_t size;
	if(!ptr)
		return;
	p = (uint8_t*)ptr - DOH_H2_MEMHDR;
	memcpy(&size, p, sizeof(size));
	((struct doh_h2_conn*)mud)->mem -= size;
	free(p);
}

static void*
doh_h2_calloc(size_t nmemb, size_t size, void* mud)
{
	void* p;
	if(size != 0 && nmemb > ((size_t)-1) / size)
		return NULL;
	p = doh_h2_malloc(nmemb*size, mud);
	if(p)
		memset(p, 0, nmemb*size);
	return p;
}

static void*
doh_h2_realloc(void* ptr, size_t size, void* mud)
{
	uint8_t* p;
	size_t old;
	if(!ptr)
		return doh_h2_malloc(size, mud);
	if(size > ((size_t)-1) - DOH_H2_MEMHDR)
		return NULL;
	p = (uint8_t*)ptr - DOH_H2_MEMHDR;
	memcpy(&old, p, sizeof(old));
	if(size > old && !doh_h2_mem_ok((struct doh_h2_conn*)mud,
		size - old))
		return NULL;
	p = (uint8_t*)realloc(p, size + DOH_H2_MEMHDR);
	if(!p)
		return NULL;
	memcpy(p, &size, sizeof(size));
	((struct doh_h2_conn*)mud)->mem -= old;
	((struct doh_h2_conn*)mud)->mem += size;
	return p + DOH_H2_MEMHDR;
}

/* ---- nghttp2 callbacks: they record state and never deliver ---- */

/** request body: the DNS message */
static nghttp2_ssize
doh_h2_read_body(nghttp2_session* session, int32_t stream_id, uint8_t* buf,
	size_t length, uint32_t* data_flags,
	nghttp2_data_source* ATTR_UNUSED(source), void* ATTR_UNUSED(cb_arg))
{
	/* by stream user data, so a detached query is never read */
	struct doh_query* doh = (struct doh_query*)
		nghttp2_session_get_stream_user_data(session, stream_id);
	size_t n;
	if(!doh)
		return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
	n = doh->msglen - doh->msg_off;
	if(n > length)
		n = length;
	memcpy(buf, doh->msg + doh->msg_off, n);
	doh->msg_off += n;
	if(doh->msg_off >= doh->msglen)
		*data_flags |= NGHTTP2_DATA_FLAG_EOF;
	return (nghttp2_ssize)n;
}

static int
doh_h2_on_begin_headers(nghttp2_session* session, const nghttp2_frame* frame,
	void* ATTR_UNUSED(cb_arg))
{
	struct doh_query* doh;
	if(frame->hd.type != NGHTTP2_HEADERS)
		return 0;
	doh = (struct doh_query*)nghttp2_session_get_stream_user_data(
		session, frame->hd.stream_id);
	/* a block without :status is a trailer block; it is ignored */
	if(doh)
		doh->h2_block = 0;
	return 0;
}

/** parse a decimal header value in full; returns 0 if it is not one */
static int
doh_h2_parse_num(const uint8_t* value, size_t len, long long* res)
{
	char v[32];
	char* end = NULL;
	if(len == 0 || len >= sizeof(v))
		return 0;
	memcpy(v, value, len);
	v[len] = 0;
	if(!isdigit((unsigned char)v[0]))
		return 0;
	errno = 0;
	*res = strtoll(v, &end, 10);
	return (errno == 0 && end && *end == 0);
}

static int
doh_h2_on_header(nghttp2_session* session, const nghttp2_frame* frame,
	const uint8_t* name, size_t namelen, const uint8_t* value,
	size_t valuelen, uint8_t ATTR_UNUSED(flags), void* ATTR_UNUSED(cb_arg))
{
	struct doh_query* doh;
	long long n;
	if(frame->hd.type != NGHTTP2_HEADERS)
		return 0;
	doh = (struct doh_query*)nghttp2_session_get_stream_user_data(
		session, frame->hd.stream_id);
	if(!doh)
		return 0;
	/* interim responses and trailers count too; nghttp2 limits a
	 * field to 64 KiB, so this does not overflow */
	doh->h2_hdr_len += namelen + valuelen + 32;
	if(doh->h2_hdr_len > DOH_H2_MAX_HEADER_LIST) {
		/* nghttp2 resets the stream, the query fails in
		 * doh_h2_on_stream_close */
		if(!doh->h2_bad)
			verbose(VERB_QUERY, "DNS-over-HTTPS: response headers "
				"longer than %d bytes", DOH_H2_MAX_HEADER_LIST);
		doh->h2_bad = 1;
		return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
	}
	/* nghttp2 checks that names are lowercase and that pseudo headers
	 * come first, so :status is the first field of a response block */
	if(namelen == 7 && memcmp(name, ":status", 7) == 0) {
		if(valuelen != 3 || !doh_h2_parse_num(value, valuelen, &n)) {
			doh->h2_bad = 1;
			return 0;
		}
		if(n >= 100 && n <= 199) {
			/* RFC 9110 section 15.2: an interim response;
			 * its fields do not describe the final one */
			doh->h2_block = 1;
			return 0;
		}
		/* the final response; same state as a new HTTP/1.1
		 * response */
		doh->h2_block = 2;
		doh->http_status = (int)n;
		doh->ctype_seen = 0;
		doh->ctype_ok = 0;
		doh->age = -1;
		return 0;
	}
	if(doh->h2_block != 2)
		return 0; /* interim response or trailers */
	if(namelen == 12 && memcmp(name, "content-type", 12) == 0) {
		/* RFC 9110 section 8.3: a single value, as on the HTTP/1.1 path */
		if(doh->ctype_seen) {
			/* logged once per response, with an excerpt: a
			 * server can repeat a long field many times */
			if(!doh->h2_bad)
				verbose(VERB_QUERY, "DNS-over-HTTPS: repeated "
					"content-type header: %.*s",
					(int)(valuelen>64?64:valuelen),
					(const char*)value);
			doh->h2_bad = 1;
			return 0;
		}
		doh->ctype_seen = 1;
		/* RFC 8484 section 6, parameters after ';' are ignored */
		doh->ctype_ok = (valuelen >= 23 && strncasecmp(
			(const char*)value, "application/dns-message", 23) == 0
			&& (valuelen == 23 || value[23] == ';' ||
			value[23] == ' ' || value[23] == '\t'));
	} else if(namelen == 3 && memcmp(name, "age", 3) == 0) {
		/* RFC 8484 section 5.1, the TTLs are decreased by Age */
		if(doh_h2_parse_num(value, valuelen, &n) && n >= 0)
			doh->age = n;
		else if(!doh->age_logged) {
			doh->age_logged = 1;
			verbose(VERB_ALGO, "DNS-over-HTTPS: ignored invalid "
				"age: %.*s", (int)(valuelen>64?64:valuelen),
				(const char*)value);
		}
	}
	return 0;
}

/** room in doh->resp for need bytes in all, need at most
 * DOH_MAX_MESSAGE_SIZE: the buffer is made at the first body bytes and
 * doubles as the body grows, so a query that waits for its answer holds
 * no response buffer. The buffers of the queries on the connection hc
 * hold at most DOH_H2_RESP_MAX bytes. Returns 1 if there is room, 0 when
 * out of memory, -1 when over DOH_H2_RESP_MAX. */
static int
doh_h2_resp_reserve(struct doh_h2_conn* hc, struct doh_query* doh,
	size_t need)
{
	size_t cap, old;
	if(doh->resp && sldns_buffer_capacity(doh->resp) >= need)
		return 1;
	old = doh->resp?sldns_buffer_capacity(doh->resp):0;
	cap = doh->resp?old*2:DOH_H2_RESP_START;
	if(cap < need)
		cap = need;
	if(cap > DOH_MAX_MESSAGE_SIZE)
		cap = DOH_MAX_MESSAGE_SIZE;
	/* the response buffers of a server's streams are bounded per
	 * connection, so by outgoing-num-tcp; a body that does not fit
	 * fails its query, the others go on */
	log_assert(hc->resp_mem >= doh->h2_resp_mem && cap > old &&
		doh->h2_resp_mem == old);
	if(cap - old > DOH_H2_RESP_MAX || hc->resp_mem >
		DOH_H2_RESP_MAX - (cap - old))
		return -1;
	if(!doh->resp) {
		doh->resp = sldns_buffer_new(cap);
		if(!doh->resp)
			return 0;
	} else if(!sldns_buffer_set_capacity(doh->resp, cap))
		return 0;
	hc->resp_mem += cap - old;
	doh->h2_resp_mem = cap;
	return 1;
}

static int
doh_h2_on_data_chunk(nghttp2_session* session, uint8_t ATTR_UNUSED(flags),
	int32_t stream_id, const uint8_t* data, size_t len,
	void* cb_arg)
{
	struct doh_h2_conn* hc = (struct doh_h2_conn*)cb_arg;
	struct doh_query* doh = (struct doh_query*)
		nghttp2_session_get_stream_user_data(session, stream_id);
	size_t pos;
	int nomem = 0, r;
	if(!doh)
		return 0;
	pos = doh->resp?sldns_buffer_position(doh->resp):0;
	/* RFC 8484 section 6: at most 65535 bytes */
	if(!doh->resp_overflow && len <= DOH_MAX_MESSAGE_SIZE - pos &&
		(r=doh_h2_resp_reserve(hc, doh, pos + len)) != 1) {
		if(r == 0)
			log_err("DNS-over-HTTPS: out of memory");
		else if(verbosity >= VERB_QUERY) {
			char m[100];
			snprintf(m, sizeof(m), "stream %d: response buffers "
				"of the connection over %d bytes, cancel it",
				(int)stream_id, (int)DOH_H2_RESP_MAX);
			doh_h2_log(VERB_QUERY, hc, m);
		}
		nomem = 1;
	}
	if(doh->resp_overflow || nomem || len > DOH_MAX_MESSAGE_SIZE - pos) {
		/* stop the server sending more: the stream closes with
		 * CANCEL and the query fails. A nonzero return here would
		 * be fatal for the whole session. */
		if(!doh->resp_overflow) {
			if(verbosity >= VERB_QUERY && !nomem) {
				char m[80];
				snprintf(m, sizeof(m), "stream %d: response "
					"larger than %d bytes, cancel it",
					(int)stream_id, DOH_MAX_MESSAGE_SIZE);
				doh_h2_log(VERB_QUERY, hc, m);
			}
			(void)nghttp2_submit_rst_stream(session,
				NGHTTP2_FLAG_NONE, stream_id, NGHTTP2_CANCEL);
		}
		doh->resp_overflow = 1;
	} else	sldns_buffer_write(doh->resp, data, len);
	return 0;
}

static int
doh_h2_on_frame_recv(nghttp2_session* session, const nghttp2_frame* frame,
	void* cb_arg)
{
	struct doh_h2_conn* hc = (struct doh_h2_conn*)cb_arg;
	hc->frames_in++;
	/* the connection is alive, an outstanding PING has its answer */
	comm_timer_disable(hc->ping_timer);
	if((frame->hd.type == NGHTTP2_HEADERS ||
		frame->hd.type == NGHTTP2_DATA) &&
		(frame->hd.flags & NGHTTP2_FLAG_END_STREAM)) {
		/* the response is complete only with END_STREAM */
		struct doh_query* doh = (struct doh_query*)
			nghttp2_session_get_stream_user_data(session,
			frame->hd.stream_id);
		if(doh)
			doh->h2_end = 1;
	}
	if(frame->hd.type == NGHTTP2_SETTINGS &&
		!(frame->hd.flags & NGHTTP2_FLAG_ACK)) {
		/* the server's connection preface (RFC 9113 section 3.4)
		 * is here; the connect timer stops in doh_h2_after_io.
		 * Only the first is logged, a server can send many. */
		if(!hc->settings_in && verbosity >= VERB_ALGO) {
			char m[64];
			snprintf(m, sizeof(m), "peer SETTINGS, "
				"MAX_CONCURRENT_STREAMS %u", (unsigned)
				nghttp2_session_get_remote_settings(session,
				NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS));
			doh_h2_log(VERB_ALGO, hc, m);
		}
		hc->settings_in = 1;
	} else if(frame->hd.type == NGHTTP2_GOAWAY) {
		/* nghttp2 closes the streams above last_stream_id with
		 * REFUSED_STREAM; those are sent again */
		if(!hc->goaway && verbosity >= VERB_QUERY) {
			char m[80];
			snprintf(m, sizeof(m), "GOAWAY received, "
				"last_stream_id %d, error %u",
				(int)frame->goaway.last_stream_id,
				(unsigned)frame->goaway.error_code);
			doh_h2_log(VERB_QUERY, hc, m);
		}
		/* logged once per connection */
		hc->goaway = 1;
	}
	return 0;
}

static int
doh_h2_on_frame_send(nghttp2_session* session, const nghttp2_frame* frame,
	void* cb_arg)
{
	struct doh_h2_conn* hc = (struct doh_h2_conn*)cb_arg;
	struct doh_query* doh;
	if(frame->hd.type != NGHTTP2_HEADERS)
		return 0;
	doh = (struct doh_query*)nghttp2_session_get_stream_user_data(
		session, frame->hd.stream_id);
	if(!doh)
		return 0;
	doh->h2_sent = 1;
	/* frames received after this show that the connection is alive */
	doh->frames_at_send = hc->frames_in;
#ifdef USE_DNSTAP
	doh_dnstap_query(doh);
#endif
	/* on a warm connection the round trip starts when the request
	 * goes out; a query that waited for the handshake counts it */
	if(!doh->h2_cold && doh->sq)
		doh->sq->last_sent_time = *hc->outnet->now_tv;
	return 0;
}

static int
doh_h2_on_stream_close(nghttp2_session* session, int32_t stream_id,
	uint32_t error_code, void* cb_arg)
{
	struct doh_h2_conn* hc = (struct doh_h2_conn*)cb_arg;
	struct doh_query* doh = (struct doh_query*)
		nghttp2_session_get_stream_user_data(session, stream_id);
	int error = NETEVENT_NOERROR, requeue = 0;
	if(!doh)
		return 0;
	if(error_code == NGHTTP2_REFUSED_STREAM && (!doh->h2_requeued ||
		!doh->h2_sent)) {
		/* RFC 9113 section 8.7: the server did not process it, so
		 * it is safe to send again; once, and without an RTT
		 * penalty. It happens after a GOAWAY, and when requests
		 * went out before the server's SETTINGS were known. A
		 * request that nghttp2 refused before it left (it was
		 * still queued at a GOAWAY) does not use up the once. */
		if(doh->h2_sent)
			doh->h2_requeued = 1;
		requeue = 1;
		doh_h2_log(VERB_QUERY, hc, "stream refused, query is sent "
			"again");
	} else if(error_code != NGHTTP2_NO_ERROR) {
		if(verbosity >= VERB_QUERY) {
			char m[64];
			snprintf(m, sizeof(m), "stream %d reset, error %u",
				(int)stream_id, (unsigned)error_code);
			doh_h2_log(VERB_QUERY, hc, m);
		}
		error = NETEVENT_CLOSED;
	} else if(!doh->h2_end) {
		/* RST_STREAM(NO_ERROR) before the end of the response,
		 * RFC 9113 section 8.1: the body is not complete */
		if(verbosity >= VERB_QUERY) {
			char m[80];
			snprintf(m, sizeof(m), "stream %d reset before the end "
				"of the response", (int)stream_id);
			doh_h2_log(VERB_QUERY, hc, m);
		}
		error = NETEVENT_CLOSED;
	} else if(doh->http_status < 200 || doh->http_status > 299) {
		if(verbosity >= VERB_QUERY) {
			char m[64];
			snprintf(m, sizeof(m), "stream %d: http status %d",
				(int)stream_id, doh->http_status);
			doh_h2_log(VERB_QUERY, hc, m);
		}
		error = NETEVENT_CLOSED;
	} else if(doh->h2_bad) {
		doh_h2_log(VERB_QUERY, hc, "malformed response headers");
		error = NETEVENT_CLOSED;
	} else if(doh->resp) {
		/* doh_finish checks the rest, as for HTTP/1.1; without a
		 * body there is no buffer, and the length check fails it */
		sldns_buffer_flip(doh->resp);
	}
	/* the stream is closed, no reset; delivered from the timer */
	doh_h2_detach(doh, 0);
	doh_done_add(hc->outnet, doh, error, requeue);
	return 0;
}

static int
doh_h2_on_error(nghttp2_session* ATTR_UNUSED(session),
	int ATTR_UNUSED(lib_error_code), const char* msg, size_t len,
	void* cb_arg)
{
	if(verbosity >= VERB_ALGO) {
		char m[256];
		snprintf(m, sizeof(m), "nghttp2: %.*s", (int)len, msg);
		doh_h2_log(VERB_ALGO, (struct doh_h2_conn*)cb_arg, m);
	}
	return 0;
}

/* ---- streams ---- */

/** add a header to the nv array */
static void
doh_h2_nv(nghttp2_nv* nv, size_t* n, const char* name, const char* value)
{
	nv[*n].name = (uint8_t*)name;
	nv[*n].namelen = strlen(name);
	nv[*n].value = (uint8_t*)value;
	nv[*n].valuelen = strlen(value);
	nv[*n].flags = NGHTTP2_NV_FLAG_NONE;
	(*n)++;
}

/** submit the query as a stream on an open connection; 0 on failure */
static int
doh_h2_submit(struct doh_h2_conn* hc, struct doh_query* doh)
{
	struct serviced_query* sq = doh->sq;
	nghttp2_nv nva[8];
	nghttp2_data_provider2 prd;
	char auth[300], clen[16];
	int port = (int)ntohs(((struct sockaddr_in*)&hc->key.addr)->sin_port);
	int32_t id;
	size_t n = 0;
	/* :authority is https://host[:port], the port left out when it is
	 * 443, as the Host header on the HTTP/1.1 path; bracket an IPv6 literal */
	if(port != UNBOUND_DNS_OVER_HTTPS_PORT)
		id = snprintf(auth, sizeof(auth), (strchr(hc->key.tls_auth_name,
			':')?"[%s]:%d":"%s:%d"), hc->key.tls_auth_name, port);
	else	id = snprintf(auth, sizeof(auth), (strchr(
			hc->key.tls_auth_name, ':')?"[%s]":"%s"),
			hc->key.tls_auth_name);
	if(id < 0 || id >= (int)sizeof(auth))
		return 0;
	snprintf(clen, sizeof(clen), "%u", (unsigned)doh->msglen);
	doh_h2_nv(nva, &n, ":method", "POST");
	doh_h2_nv(nva, &n, ":scheme", "https");
	doh_h2_nv(nva, &n, ":authority", auth);
	doh_h2_nv(nva, &n, ":path", sq->https_path);
	/* RFC 8484 section 4.1 and 6 */
	doh_h2_nv(nva, &n, "accept", "application/dns-message");
	doh_h2_nv(nva, &n, "content-type", "application/dns-message");
	/* some servers want content-length on a POST also with h2 */
	doh_h2_nv(nva, &n, "content-length", clen);
	if(hc->outnet->doh_user_agent)
		doh_h2_nv(nva, &n, "user-agent", hc->outnet->doh_user_agent);
	memset(&prd, 0, sizeof(prd));
	prd.read_callback = doh_h2_read_body;
	doh->msg_off = 0;
	/* the stream user data is the query; nghttp2 copies the headers.
	 * Beyond the server's MAX_CONCURRENT_STREAMS (100 until its
	 * SETTINGS arrive) nghttp2 holds the HEADERS in its queue. */
	id = nghttp2_submit_request2(hc->session, NULL, nva, n, &prd, doh);
	if(id < 0) {
		if(verbosity >= VERB_QUERY) {
			char m[80];
			snprintf(m, sizeof(m), "cannot submit request: %s",
				nghttp2_strerror(id));
			doh_h2_log(VERB_QUERY, hc, m);
		}
		return 0;
	}
	doh->stream_id = id;
	if(verbosity >= VERB_QUERY) {
		char a[128];
		struct timeval* now = hc->outnet->now_tv;
		addr_to_str(&sq->addr, sq->addrlen, a, sizeof(a));
		verbose(VERB_QUERY, "DNS-over-HTTPS h2 POST https://%s%s "
			"stream %d to %s port %d (%d on the connection, "
			"deadline %d msec)", sq->tls_auth_name,
			sq->https_path, (int)id, a, port, hc->num_queries,
			(int)(doh->deadline.tv_sec - now->tv_sec)*1000 +
			(int)(doh->deadline.tv_usec - now->tv_usec)/1000);
	}
	return 1;
}

/** submit an attached query; when that is not possible, the connection
 * drains and the query is sent again on another one */
static void
doh_h2_submit_or_requeue(struct doh_h2_conn* hc, struct doh_query* doh)
{
	if(doh_h2_submit(hc, doh))
		return;
	doh_h2_drain(hc, "no new streams possible, drain");
	doh_h2_detach(doh, 0);
	if(!doh->h2_requeued) {
		doh->h2_requeued = 1;
		doh_done_add(hc->outnet, doh, NETEVENT_NOERROR, 1);
	} else	doh_done_add(hc->outnet, doh, NETEVENT_CLOSED, 0);
}

/** attach a query to a connection; it is submitted when the connection
 * is open. Returns 1; failures are delivered from the done list. */
static int
doh_h2_attach(struct doh_h2_conn* hc, struct doh_query* doh)
{
	/* the response buffer is made when the body arrives, and counted
	 * against the connection (DOH_H2_RESP_MAX) */
	if(doh->resp) {
		sldns_buffer_free(doh->resp);
		doh->resp = NULL;
	}
	doh->h2_resp_mem = 0;
	doh->h2_tries++;
	doh->resp_overflow = 0;
	doh->ctype_ok = 0;
	doh->ctype_seen = 0;
	doh->age = -1;
	doh->http_status = 0;
	doh->h2_block = 0;
	doh->h2_bad = 0;
	doh->age_logged = 0;
	doh->h2_hdr_len = 0;
	doh->h2_end = 0;
	doh->h2_sent = 0;
	doh->h2 = hc;
	doh->pi = hc->pi;
	doh->h2_next = NULL;
	doh->h2_prev = hc->q_last;
	if(hc->q_last)
		hc->q_last->h2_next = doh;
	else	hc->q_first = doh;
	hc->q_last = doh;
	hc->num_queries++;
	comm_timer_disable(hc->idle_timer);
	if(hc->state != doh_h2_open) {
		/* waits for the handshake; the round trip includes it */
		doh->h2_cold = 1;
		doh->sq->last_sent_time = *hc->outnet->now_tv;
		return 1;
	}
	doh->h2_cold = 0;
	doh_h2_submit_or_requeue(hc, doh);
	doh_h2_pump(hc);
	return 1;
}

/* ---- connection I/O ---- */

/** follow the frame headers in the bytes from the server, before they
 * go to nghttp2 (RFC 9113 section 4.1; the server's preface is a
 * SETTINGS frame, there is no other preamble). Returns 0 if a header
 * block has more than DOH_H2_MAX_CONTINUATIONS CONTINUATION frames: a
 * CONTINUATION flood. nghttp2 before 1.61.0 does not limit those, and
 * goes on decoding the header blocks it ignores, after a stream reset. */
static int
doh_h2_frame_scan(struct doh_h2_conn* hc, const uint8_t* data, size_t len)
{
	while(len > 0) {
		size_t n;
		if(hc->f_left > 0) {
			n = (len < hc->f_left)?len:hc->f_left;
			hc->f_left -= n;
			data += n;
			len -= n;
			continue;
		}
		n = sizeof(hc->fh) - hc->fh_len;
		if(n > len)
			n = len;
		memcpy(hc->fh + hc->fh_len, data, n);
		hc->fh_len += n;
		data += n;
		len -= n;
		if(hc->fh_len < sizeof(hc->fh))
			break;
		hc->fh_len = 0;
		hc->f_left = ((size_t)hc->fh[0]<<16) | ((size_t)hc->fh[1]<<8) |
			(size_t)hc->fh[2];
		if(hc->fh[3] == NGHTTP2_CONTINUATION) {
			if(++hc->f_cont > DOH_H2_MAX_CONTINUATIONS) {
				doh_h2_log(VERB_QUERY, hc, "too many "
					"CONTINUATION frames, close");
				return 0;
			}
		} else	hc->f_cont = 0;
	}
	return 1;
}

/** SSL_read calls per doh_h2_read: a server that sends faster than
 * the frames are processed must not keep the worker in one callback */
#define DOH_H2_READ_MAX 4

/** read what SSL has and feed it to nghttp2. Returns 1 when it would
 * block, 2 when it stopped at DOH_H2_READ_MAX reads with maybe more to
 * read, 0 on error, -1 on end of stream. */
static int
doh_h2_read(struct doh_h2_conn* hc, int* want_write)
{
	uint8_t buf[16384];
	int nread = 0;
	while(1) {
		int r, e;
		ERR_clear_error();
		r = SSL_read((SSL*)hc->ssl, buf, (int)sizeof(buf));
		if(r > 0) {
			nghttp2_ssize n;
			if(!doh_h2_frame_scan(hc, buf, (size_t)r))
				return 0;
			n = nghttp2_session_mem_recv2(hc->session, buf,
				(size_t)r);
			if(n < 0) {
				if(verbosity >= VERB_QUERY) {
					char m[80];
					snprintf(m, sizeof(m), "protocol "
						"error: %s",
						nghttp2_strerror((int)n));
					doh_h2_log(VERB_QUERY, hc, m);
				}
				return 0;
			}
			if(hc->state == doh_h2_dead)
				return 0;
			if(++nread >= DOH_H2_READ_MAX)
				return 2;
			continue;
		}
		e = SSL_get_error((SSL*)hc->ssl, r);
		if(e == SSL_ERROR_WANT_READ)
			return 1;
		if(e == SSL_ERROR_WANT_WRITE) {
			*want_write = 1;
			return 1;
		}
		/* OpenSSL: no SSL_shutdown after these */
		if(e == SSL_ERROR_SSL || e == SSL_ERROR_SYSCALL)
			hc->ssl_fatal = 1;
		if(e == SSL_ERROR_ZERO_RETURN ||
			(e == SSL_ERROR_SYSCALL && ERR_peek_error() == 0))
			return -1;
		log_crypto_err_io("DNS-over-HTTPS h2: SSL_read", e);
		return 0;
	}
}

/** write what nghttp2 has. Returns 0 on error. */
static int
doh_h2_write(struct doh_h2_conn* hc, int* want_write)
{
	while(1) {
		if(hc->out_off < hc->out_len) {
			int r, e;
			ERR_clear_error();
			/* on WANT_WRITE it is retried with the same buffer
			 * and length; the buffer only changes once it is
			 * written in full */
			r = SSL_write((SSL*)hc->ssl, hc->outbuf + hc->out_off,
				(int)(hc->out_len - hc->out_off));
			if(r > 0) {
				/* progress: doh_h2_after_io starts the
				 * stall time again if output is left */
				comm_timer_disable(hc->write_timer);
				hc->out_off += (size_t)r;
				continue;
			}
			e = SSL_get_error((SSL*)hc->ssl, r);
			if(e == SSL_ERROR_WANT_WRITE) {
				*want_write = 1;
				return 1;
			}
			if(e == SSL_ERROR_WANT_READ)
				return 1; /* we always listen for read */
			if(e == SSL_ERROR_SSL || e == SSL_ERROR_SYSCALL)
				hc->ssl_fatal = 1;
			log_crypto_err_io("DNS-over-HTTPS h2: SSL_write", e);
			return 0;
		}
		hc->out_off = hc->out_len = 0;
		while(hc->out_len < DOH_H2_OUT_FILL) {
			const uint8_t* data;
			nghttp2_ssize n = nghttp2_session_mem_send2(
				hc->session, &data);
			if(n < 0) {
				if(verbosity >= VERB_QUERY) {
					char m[80];
					snprintf(m, sizeof(m), "nghttp2 "
						"send: %s",
						nghttp2_strerror((int)n));
					doh_h2_log(VERB_QUERY, hc, m);
				}
				return 0;
			}
			if(n == 0)
				break;
			/* data is valid until the next mem_send2 call:
			 * copy it, the buffer grows if it does not fit */
			if(hc->out_len + (size_t)n > hc->out_cap) {
				size_t cap = hc->out_len + (size_t)n;
				uint8_t* nb = (uint8_t*)realloc(hc->outbuf,
					cap);
				if(!nb) {
					log_err("DNS-over-HTTPS: out of "
						"memory");
					return 0;
				}
				hc->outbuf = nb;
				hc->out_cap = cap;
			}
			memcpy(hc->outbuf + hc->out_len, data, (size_t)n);
			hc->out_len += (size_t)n;
		}
		if(hc->out_len == 0)
			return 1;
	}
}

/** close the connection, with a GOAWAY when the session is up. Its
 * queries, if any, fail. */
static void
doh_h2_close(struct doh_h2_conn* hc, const char* why)
{
	if(hc->state == doh_h2_dead)
		return;
	doh_h2_log(VERB_QUERY, hc, why);
	if(hc->session && hc->ssl && !hc->ssl_fatal &&
		!hc->user_data_stale && !hc->mem_over) {
		int ww = 0;
		/* best effort, the socket closes right after */
		(void)nghttp2_session_terminate_session(hc->session,
			NGHTTP2_NO_ERROR);
		(void)doh_h2_write(hc, &ww);
	}
	doh_h2_kill(hc, NETEVENT_CLOSED);
}

/** the connection drains: requests that nghttp2 still holds in its
 * queue (beyond the server's MAX_CONCURRENT_STREAMS) are taken off it
 * and sent on another connection now. nghttp2 would refuse them only
 * when a stream slot frees, maybe at a deadline. They never left, so
 * that does not use up the one requeue. Not inside nghttp2 callbacks. */
static void
doh_h2_move_unsent(struct doh_h2_conn* hc)
{
	struct doh_query* doh, *next;
	int n = 0;
	for(doh = hc->q_first; doh; doh = next) {
		next = doh->h2_next;
		if(doh->h2_sent)
			continue;
		/* cancels the queued HEADERS, no frame goes out */
		doh_h2_detach(doh, 1);
		doh_done_add(hc->outnet, doh, NETEVENT_NOERROR, 1);
		n++;
	}
	if(n && verbosity >= VERB_QUERY) {
		char m[80];
		snprintf(m, sizeof(m), "%d queued requests not sent, they go "
			"to another connection", n);
		doh_h2_log(VERB_QUERY, hc, m);
	}
}

/** after I/O on an open or draining connection: decide what it does
 * next. Not inside nghttp2 callbacks. */
static void
doh_h2_after_io(struct doh_h2_conn* hc, int want_write)
{
	if(doh_h2_stale_kill(hc))
		return;
	/* the server's preface arrived, it is in time */
	if(hc->settings_in && comm_timer_is_set(hc->connect_timer))
		comm_timer_disable(hc->connect_timer);
	/* a SETTINGS frame, the first or a later one, may have raised
	 * MAX_CONCURRENT_STREAMS: room for the queries that wait */
	doh_h2_room_freed(hc);
	/* new streams go to a new connection after a GOAWAY, or when the
	 * stream ids run out (RFC 9113 section 5.1.1) */
	if(hc->state == doh_h2_open) {
		if(hc->goaway)
			doh_h2_drain(hc, "drain after GOAWAY");
		else if(!nghttp2_session_check_request_allowed(hc->session))
			doh_h2_drain(hc, "drain, no new requests allowed");
		else if(nghttp2_session_get_next_stream_id(hc->session) >
			DOH_H2_LAST_STREAM_ID)
			doh_h2_drain(hc, "drain, stream ids used up");
		if(hc->state == doh_h2_draining)
			doh_h2_move_unsent(hc);
		if(doh_h2_stale_kill(hc))
			return;
	}
	if(hc->num_queries == 0) {
		struct outside_network* outnet = hc->outnet;
		if(hc->state == doh_h2_draining) {
			doh_h2_close(hc, "drained, close");
			return;
		}
		/* it was full and a new connection took its place in the
		 * pool; it gets no new queries, so it does not stay idle */
		if(!hc->in_tree) {
			doh_h2_close(hc, "out of the pool and idle, close");
			return;
		}
		/* queries wait for a slot and this idle connection holds
		 * one: give it up now, not after the idle timeout */
		if(outnet->doh_wait_first &&
			outnet->doh_num_active >= outnet->num_tcp &&
			!doh_h2_has_waiter(hc)) {
			doh_h2_close(hc, "idle while queries wait for a slot, "
				"close");
			return;
		}
		if(!comm_timer_is_set(hc->idle_timer)) {
			struct timeval tv;
			int t = hc->outnet->https_upstream_idle_timeout;
			tv.tv_sec = t/1000;
			tv.tv_usec = (t%1000)*1000;
			comm_timer_set(hc->idle_timer, &tv);
		}
	}
	if(!nghttp2_session_want_read(hc->session) &&
		!nghttp2_session_want_write(hc->session) &&
		hc->out_off >= hc->out_len) {
		/* the session ended, after a fatal error or GOAWAY */
		doh_h2_log(VERB_QUERY, hc, "session ended");
		doh_h2_kill(hc, NETEVENT_CLOSED);
		return;
	}
	/* output that SSL_write takes none of: the server does not read.
	 * The timer is not started again while it runs, so frames that
	 * keep coming from the server do not put it off; only a write
	 * that makes progress (doh_h2_write) or no output stops it */
	if(hc->out_off < hc->out_len) {
		if(!comm_timer_is_set(hc->write_timer)) {
			struct timeval tv;
			int t = hc->outnet->https_upstream_connect_timeout;
			if(t < 1000)
				t = 1000;
			tv.tv_sec = t/1000;
			tv.tv_usec = (t%1000)*1000;
			comm_timer_set(hc->write_timer, &tv);
		}
	} else	comm_timer_disable(hc->write_timer);
	/* full duplex: always read, write when output is left */
	if(hc->cp)
		comm_point_listen_for_rw(hc->cp, 1,
			want_write || hc->out_off < hc->out_len);
}

/** read, process and write on an open or draining connection; then
 * decide what the connection does next. Not inside nghttp2 callbacks.
 * A connection without SSL (the unit test) does no I/O here. */
static void
doh_h2_pump(struct doh_h2_conn* hc)
{
	int want_write = 0, more = 0, r;
	if(!hc->session || (hc->state != doh_h2_open &&
		hc->state != doh_h2_draining))
		return;
	if(hc->in_pump) {
		hc->pump_again = 1;
		return;
	}
	hc->in_pump = 1;
	if(hc->ssl) do {
		hc->pump_again = 0;
		/* mem_recv and mem_send run the callbacks */
		if(doh_h2_stale_kill(hc))
			break;
		r = doh_h2_read(hc, &want_write);
		more = (r == 2);
		if(r == 0) {
			doh_h2_log(VERB_QUERY, hc, "connection failed");
			doh_h2_kill(hc, NETEVENT_CLOSED);
			break;
		}
		if(r < 0) {
			/* the server closed the connection; idle, that is
			 * normal, else its queries fail */
			if(hc->num_queries == 0)
				doh_h2_log(VERB_QUERY, hc, "closed by peer");
			else	doh_h2_log(VERB_QUERY, hc, "closed by peer "
					"with streams open");
			doh_h2_kill(hc, NETEVENT_CLOSED);
			break;
		}
		/* a read can queue SETTINGS ACK, WINDOW_UPDATE, PING ACK
		 * and RST_STREAM: always write after it */
		if(doh_h2_stale_kill(hc))
			break;
		if(!doh_h2_write(hc, &want_write)) {
			doh_h2_log(VERB_QUERY, hc, "write failed");
			doh_h2_kill(hc, NETEVENT_CLOSED);
			break;
		}
	} while(hc->pump_again && hc->state != doh_h2_dead);
	hc->in_pump = 0;
	doh_h2_after_io(hc, want_write);
	/* the read stopped at its limit: SSL may hold decrypted data that
	 * no socket event announces, so continue from a timer, after
	 * the other events of this worker. The delay is 1 usec, not 0:
	 * mini_event does not update its clock between timer callbacks,
	 * so a zero timer re-armed from its own callback is due again in
	 * the same pass and the poll for the other events never runs. */
	if(more && hc->state != doh_h2_dead) {
		struct timeval tv;
		memset(&tv, 0, sizeof(tv));
		tv.tv_usec = 1;
		comm_timer_set(hc->read_timer, &tv);
	}
}

/** start the nghttp2 client session after h2 was negotiated, and
 * submit the queries that waited. Returns 0 on failure. */
static int
doh_h2_session_start(struct doh_h2_conn* hc)
{
	nghttp2_session_callbacks* cbs;
	nghttp2_option* opt;
	nghttp2_settings_entry iv[3];
	nghttp2_mem mem;
	struct doh_query* doh, *next;
	int r;
	memset(&mem, 0, sizeof(mem));
	mem.mem_user_data = hc;
	mem.malloc = doh_h2_malloc;
	mem.free = doh_h2_free;
	mem.calloc = doh_h2_calloc;
	mem.realloc = doh_h2_realloc;
	if(nghttp2_session_callbacks_new(&cbs) != 0)
		return 0;
	nghttp2_session_callbacks_set_on_begin_headers_callback(cbs,
		doh_h2_on_begin_headers);
	nghttp2_session_callbacks_set_on_header_callback(cbs,
		doh_h2_on_header);
	nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cbs,
		doh_h2_on_data_chunk);
	nghttp2_session_callbacks_set_on_frame_recv_callback(cbs,
		doh_h2_on_frame_recv);
	nghttp2_session_callbacks_set_on_frame_send_callback(cbs,
		doh_h2_on_frame_send);
	nghttp2_session_callbacks_set_on_stream_close_callback(cbs,
		doh_h2_on_stream_close);
	nghttp2_session_callbacks_set_error_callback2(cbs, doh_h2_on_error);
	if(nghttp2_option_new(&opt) != 0) {
		nghttp2_session_callbacks_del(cbs);
		return 0;
	}
	/* the flood limits are set here, not left to the defaults of the
	 * nghttp2 version at hand; the values are those of nghttp2 1.71.
	 * Requests above the server's MAX_CONCURRENT_STREAMS wait in the
	 * nghttp2 queue; before the server's SETTINGS arrive, at most
	 * this many go out */
	nghttp2_option_set_peer_max_concurrent_streams(opt, 100);
	/* the request header block is small, :path from the config is
	 * the only long field */
	nghttp2_option_set_max_send_header_block_length(opt, 65536);
	/* the HPACK encoder's table, whatever size the server allows */
	nghttp2_option_set_max_deflate_dynamic_table_size(opt, 4096);
	/* responses are copied out as they arrive, so nghttp2 sends
	 * WINDOW_UPDATE itself */
	nghttp2_option_set_no_auto_window_update(opt, 0);
	/* PING and SETTINGS ACKs that wait unsent, as when the server
	 * does not read its socket; above this the session ends with
	 * NGHTTP2_ERR_FLOODED (before nghttp2 1.39.2 a fixed 10000) */
#if defined(HAVE_DECL_NGHTTP2_OPTION_SET_MAX_OUTBOUND_ACK) && \
	HAVE_DECL_NGHTTP2_OPTION_SET_MAX_OUTBOUND_ACK
	nghttp2_option_set_max_outbound_ack(opt, 1000);
#endif
	/* entries in one SETTINGS frame; more end the session with
	 * ENHANCE_YOUR_CALM (no limit before nghttp2 1.41.0) */
#if defined(HAVE_DECL_NGHTTP2_OPTION_SET_MAX_SETTINGS) && \
	HAVE_DECL_NGHTTP2_OPTION_SET_MAX_SETTINGS
	nghttp2_option_set_max_settings(opt, 32);
#endif
	/* CONTINUATION frames in one header block (no limit before
	 * nghttp2 1.61.0); the header list itself is limited by
	 * DOH_H2_MAX_HEADER_LIST in doh_h2_on_header */
#if defined(HAVE_DECL_NGHTTP2_OPTION_SET_MAX_CONTINUATIONS) && \
	HAVE_DECL_NGHTTP2_OPTION_SET_MAX_CONTINUATIONS
	nghttp2_option_set_max_continuations(opt, 8);
#endif
	/* nghttp2 copies the allocator and the options */
	r = nghttp2_session_client_new3(&hc->session, cbs, hc, opt, &mem);
	nghttp2_option_del(opt);
	nghttp2_session_callbacks_del(cbs);
	if(r != 0) {
		hc->session = NULL;
		return 0;
	}
	/* no server push; and no server initiated streams at all. The
	 * header list size tells the server the limit of doh_h2_on_header */
	iv[0].settings_id = NGHTTP2_SETTINGS_ENABLE_PUSH;
	iv[0].value = 0;
	iv[1].settings_id = NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS;
	iv[1].value = 0;
	iv[2].settings_id = NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE;
	iv[2].value = DOH_H2_MAX_HEADER_LIST;
	if(nghttp2_submit_settings(hc->session, NGHTTP2_FLAG_NONE, iv, 3)
		!= 0)
		return 0;
	hc->state = doh_h2_open;
	for(doh = hc->q_first; doh; doh = next) {
		next = doh->h2_next;
		doh_h2_submit_or_requeue(hc, doh);
	}
	return 1;
}

/** the server did not negotiate h2: remember it, close the probe
 * connection, and send its queries with HTTP/1.1. No infra penalty. */
static void
doh_h2_fallback_h1(struct doh_h2_conn* hc, const char* alpn)
{
	struct outside_network* outnet = hc->outnet;
	int h1;
	if(verbosity >= VERB_QUERY) {
		char m[128];
		snprintf(m, sizeof(m), "ALPN '%s', no h2: use HTTP/1.1 for "
			"%d seconds", alpn, DOH_H1_ONLY_SECS);
		doh_h2_log(VERB_QUERY, hc, m);
	}
	doh_h1_only_set(hc);
	/* when the mark is set they go to HTTP/1.1, which is not another
	 * HTTP/2 try; without it (out of memory) they come back to HTTP/2,
	 * and the try counts, so that cannot repeat without end */
	h1 = (rbtree_search(outnet->doh_h1_only, &hc->key) != NULL);
	while(hc->q_first) {
		struct doh_query* doh = hc->q_first;
		doh_h2_detach(doh, 0);
		if(h1 && doh->h2_tries > 0)
			doh->h2_tries--;
		/* dispatched from the done timer, after this connection
		 * is freed and its slot is free again */
		doh_done_add(outnet, doh, NETEVENT_NOERROR, 1);
	}
	doh_h2_kill(hc, NETEVENT_CLOSED);
}

/** TLS handshake done: check the peer as netevent's ssl_handshake does,
 * then look at the ALPN result */
static void
doh_h2_handshake_done(struct doh_h2_conn* hc)
{
	SSL* ssl = (SSL*)hc->ssl;
	const unsigned char* alpn = NULL;
	unsigned int alpnlen = 0;
	char a[32];
	if((SSL_get_verify_mode(ssl)&SSL_VERIFY_PEER)) {
#ifdef HAVE_SSL_GET1_PEER_CERTIFICATE
		X509* x = SSL_get1_peer_certificate(ssl);
#else
		X509* x = SSL_get_peer_certificate(ssl);
#endif
		if(!x) {
			doh_h2_log(VERB_QUERY, hc, "SSL connection failed: "
				"no peer certificate");
			doh_h2_kill(hc, NETEVENT_CLOSED);
			return;
		}
		X509_free(x);
		if(SSL_get_verify_result(ssl) != X509_V_OK) {
			if(verbosity >= VERB_QUERY) {
				char m[200];
				snprintf(m, sizeof(m), "SSL connection "
					"failed: certificate verify failed: "
					"%s", X509_verify_cert_error_string(
					SSL_get_verify_result(ssl)));
				doh_h2_log(VERB_QUERY, hc, m);
			}
			doh_h2_kill(hc, NETEVENT_CLOSED);
			return;
		}
	}
	/* the connect timer runs on until the server's SETTINGS arrive,
	 * a server that sends nothing after the handshake is closed at
	 * https-upstream-connect-timeout too */
	SSL_get0_alpn_selected(ssl, &alpn, &alpnlen);
	if(alpnlen >= sizeof(a))
		alpnlen = sizeof(a)-1;
	if(alpnlen)
		memcpy(a, alpn, alpnlen);
	a[alpnlen] = 0;
	if(alpnlen != 2 || memcmp(a, "h2", 2) != 0) {
		doh_h2_fallback_h1(hc, a);
		return;
	}
	/* RFC 9113 section 9.2: HTTP/2 over TLS needs TLS 1.2 or later.
	 * A connection failure, as a bad certificate: no HTTP/1.1 either,
	 * a server that picks h2 over old TLS is not trusted to do better
	 * with HTTP/1.1 */
	if(SSL_version(ssl) < TLS1_2_VERSION) {
		char m[96];
		snprintf(m, sizeof(m), "ALPN h2 over %s, HTTP/2 needs TLS 1.2 "
			"or later, connection failed", SSL_get_version(ssl));
		doh_h2_log(VERB_OPS, hc, m);
		doh_h2_kill(hc, NETEVENT_CLOSED);
		return;
	}
	if(verbosity >= VERB_QUERY) {
		char m[80];
		snprintf(m, sizeof(m), "connected, %s, ALPN h2, %d queries "
			"waiting", SSL_get_version(ssl), hc->num_queries);
		doh_h2_log(VERB_QUERY, hc, m);
	}
	if(!doh_h2_session_start(hc)) {
		log_err("DNS-over-HTTPS: could not start the nghttp2 session");
		doh_h2_kill(hc, NETEVENT_CLOSED);
		return;
	}
	doh_h2_pump(hc);
}

int
doh_h2_io_cb(struct comm_point* ATTR_UNUSED(c), void* arg, int error,
	struct comm_reply* ATTR_UNUSED(rep))
{
	struct doh_h2_conn* hc = (struct doh_h2_conn*)arg;
	if(hc->state == doh_h2_dead)
		return 0;
	if(error != NETEVENT_NOERROR) {
		doh_h2_kill(hc, NETEVENT_CLOSED);
		return 0;
	}
	if(hc->state == doh_h2_connecting) {
		int err = 0;
		socklen_t len = (socklen_t)sizeof(err);
		/* pending error of the nonblocking connect, as in
		 * util/netevent.c comm_point_tcp_handle_write */
		if(getsockopt(hc->fd, SOL_SOCKET, SO_ERROR, (void*)&err,
			&len) < 0) {
#ifndef USE_WINSOCK
			err = errno;
#else
			err = WSAGetLastError();
#endif
		}
#ifndef USE_WINSOCK
#if defined(EINPROGRESS) && defined(EWOULDBLOCK)
		if(err == EINPROGRESS || err == EWOULDBLOCK)
			return 0; /* not yet */
#endif
#else /* USE_WINSOCK */
		if(err == WSAEINPROGRESS)
			return 0; /* not yet */
		if(err == WSAEWOULDBLOCK) {
			ub_winsock_tcp_wouldblock(comm_point_internal(hc->cp),
				UB_EV_WRITE);
			return 0;
		}
#endif /* USE_WINSOCK */
		if(err != 0) {
			if(verbosity >= VERB_QUERY) {
				char m[128];
				snprintf(m, sizeof(m), "connect failed: %s",
#ifndef USE_WINSOCK
					strerror(err)
#else
					wsa_strerror(err)
#endif
					);
				doh_h2_log(VERB_QUERY, hc, m);
			}
			doh_h2_kill(hc, NETEVENT_CLOSED);
			return 0;
		}
		hc->state = doh_h2_handshake;
	}
	if(hc->state == doh_h2_handshake) {
		int r, e;
		ERR_clear_error();
		r = SSL_do_handshake((SSL*)hc->ssl);
		if(r != 1) {
			e = SSL_get_error((SSL*)hc->ssl, r);
			if(e == SSL_ERROR_WANT_READ) {
				comm_point_listen_for_rw(hc->cp, 1, 0);
				return 0;
			}
			if(e == SSL_ERROR_WANT_WRITE) {
				comm_point_listen_for_rw(hc->cp, 0, 1);
				return 0;
			}
			if(verbosity >= VERB_QUERY)
				log_crypto_err_io("DNS-over-HTTPS h2: SSL "
					"handshake failed", e);
			doh_h2_kill(hc, NETEVENT_CLOSED);
			return 0;
		}
		doh_h2_handshake_done(hc);
		return 0;
	}
	doh_h2_pump(hc);
	return 0;
}

void
doh_h2_connect_timer_cb(void* arg)
{
	struct doh_h2_conn* hc = (struct doh_h2_conn*)arg;
	if(hc->state == doh_h2_connecting || hc->state == doh_h2_handshake) {
		doh_h2_log(VERB_QUERY, hc, "connect and TLS handshake timed "
			"out");
		doh_h2_kill(hc, NETEVENT_TIMEOUT);
		return;
	}
	/* RFC 9113 section 3.4: the server sends SETTINGS first. One
	 * that is silent after the handshake fails its streams now, so
	 * the iterator tries other servers. */
	if((hc->state == doh_h2_open || hc->state == doh_h2_draining) &&
		!hc->settings_in) {
		doh_h2_log(VERB_QUERY, hc, "no SETTINGS from the server "
			"after the TLS handshake, timed out");
		doh_h2_kill(hc, NETEVENT_TIMEOUT);
	}
}

void
doh_h2_idle_timer_cb(void* arg)
{
	struct doh_h2_conn* hc = (struct doh_h2_conn*)arg;
	if(hc->num_queries > 0 || hc->state != doh_h2_open)
		return;
	doh_h2_close(hc, "idle timeout, close");
}

void
doh_h2_read_timer_cb(void* arg)
{
	/* continue a read that stopped at DOH_H2_READ_MAX */
	doh_h2_pump((struct doh_h2_conn*)arg);
}

/** a stream passed its deadline and nothing came back since it was
 * sent: send a PING, unless one is out already. If no frame at all
 * comes back within max(https-upstream-connect-timeout, 1000) msec,
 * the connection is silent and doh_h2_ping_timer_cb closes it. */
static void
doh_h2_ping(struct doh_h2_conn* hc)
{
	struct timeval tv;
	int t = hc->outnet->https_upstream_connect_timeout;
	if(!hc->session || (hc->state != doh_h2_open &&
		hc->state != doh_h2_draining) ||
		comm_timer_is_set(hc->ping_timer))
		return;
	if(nghttp2_submit_ping(hc->session, NGHTTP2_FLAG_NONE, NULL) != 0)
		return;
	if(t < 1000)
		t = 1000;
	tv.tv_sec = t/1000;
	tv.tv_usec = (t%1000)*1000;
	comm_timer_set(hc->ping_timer, &tv);
	if(verbosity >= VERB_QUERY) {
		char m[80];
		snprintf(m, sizeof(m), "nothing received since the request, "
			"PING, wait %d msec", t);
		doh_h2_log(VERB_QUERY, hc, m);
	}
}

void
doh_h2_ping_timer_cb(void* arg)
{
	struct doh_h2_conn* hc = (struct doh_h2_conn*)arg;
	if(hc->state != doh_h2_open && hc->state != doh_h2_draining)
		return;
	/* no frame at all since the PING (a frame stops this timer):
	 * the connection is silent. Close it; its queries fail and the
	 * iterator tries other servers */
	log_addr(VERB_QUERY, "DNS-over-HTTPS h2 connection silent since the "
		"request, close it, to", &hc->key.addr, hc->key.addrlen);
	doh_h2_kill(hc, NETEVENT_TIMEOUT);
}

void
doh_h2_write_timer_cb(void* arg)
{
	struct doh_h2_conn* hc = (struct doh_h2_conn*)arg;
	if((hc->state != doh_h2_open && hc->state != doh_h2_draining) ||
		hc->out_off >= hc->out_len)
		return;
	/* for max(https-upstream-connect-timeout, 1000) msec SSL_write
	 * took none of the output: the server does not read. Its queries
	 * fail and the iterator tries other servers; nghttp2 would only
	 * queue more for it, up to DOH_H2_MEM_MAX */
	log_addr(VERB_QUERY, "DNS-over-HTTPS h2 connection takes no output, "
		"the server does not read, close it, to", &hc->key.addr,
		hc->key.addrlen);
	doh_h2_kill(hc, NETEVENT_TIMEOUT);
}

/** open a new connection to the server of the serviced query and put it
 * in the pool. It takes a DoH slot. Returns NULL on failure. */
static struct doh_h2_conn*
doh_h2_conn_create(struct outside_network* outnet, struct serviced_query* sq)
{
	struct doh_h2_conn* hc = (struct doh_h2_conn*)calloc(1, sizeof(*hc));
	struct timeval tv;
	int fd;
	if(!hc) {
		log_err("DNS-over-HTTPS: out of memory");
		return NULL;
	}
	hc->outnet = outnet;
	hc->fd = -1;
	doh_h2_key_set(&hc->key, sq);
	hc->key.tls_auth_name = strdup(sq->tls_auth_name);
	hc->node.key = &hc->key;
	hc->out_cap = 16384;
	hc->outbuf = (uint8_t*)malloc(hc->out_cap);
	hc->connect_timer = comm_timer_create(outnet->base,
		doh_h2_connect_timer_cb, hc);
	hc->idle_timer = comm_timer_create(outnet->base,
		doh_h2_idle_timer_cb, hc);
	hc->read_timer = comm_timer_create(outnet->base,
		doh_h2_read_timer_cb, hc);
	hc->ping_timer = comm_timer_create(outnet->base,
		doh_h2_ping_timer_cb, hc);
	hc->write_timer = comm_timer_create(outnet->base,
		doh_h2_write_timer_cb, hc);
	if(!hc->key.tls_auth_name || !hc->outbuf || !hc->connect_timer ||
		!hc->idle_timer || !hc->read_timer || !hc->ping_timer ||
		!hc->write_timer) {
		log_err("DNS-over-HTTPS: out of memory");
		goto fail;
	}
	fd = outnet_get_tcp_fd(&sq->addr, sq->addrlen, outnet->tcp_mss,
		outnet->ip_dscp, 1);
	if(fd == -1)
		goto fail;
	/* the outgoing-interface, as for DNS-over-TLS */
	if(!outnet_bind_outgoing_tcp(outnet, &sq->addr, sq->addrlen, fd,
		&hc->pi))
		goto fail; /* it closed fd */
	fd_set_nonblock(fd);
	if(!outnet_tcp_connect(fd, &sq->addr, sq->addrlen))
		goto fail; /* it closed fd */
	hc->cp = comm_point_create_raw(outnet->base, fd, 1, doh_h2_io_cb, hc);
	if(!hc->cp) {
		log_err("DNS-over-HTTPS: out of memory");
		sock_close(fd);
		goto fail;
	}
	/* SNI and host name verification as on the HTTP/1.1 path; the SSL is
	 * owned here, a raw comm point does not free it */
	if(!setup_comm_ssl(hc->cp, outnet, fd, hc->key.tls_auth_name)) {
		hc->ssl = hc->cp->ssl;
		hc->cp->ssl = NULL;
		/* take the fd out of the event base before closing it */
		comm_point_delete(hc->cp);
		hc->cp = NULL;
		sock_close(fd);
		goto fail;
	}
	hc->ssl = hc->cp->ssl;
	hc->cp->ssl = NULL;
	/* only this SSL offers h2 and http/1.1, not the shared SSL_CTX */
	if(!outgoing_ssl_alpn_doh(hc->ssl)) {
		comm_point_delete(hc->cp);
		hc->cp = NULL;
		sock_close(fd);
		goto fail;
	}
	hc->fd = fd;
	hc->state = doh_h2_connecting;
	outnet->doh_num_active++;
	hc->all_next = outnet->doh_h2_all;
	if(outnet->doh_h2_all)
		outnet->doh_h2_all->all_prev = hc;
	outnet->doh_h2_all = hc;
	(void)rbtree_insert(outnet->doh_h2_pool, &hc->node);
	hc->in_tree = 1;
	tv.tv_sec = outnet->https_upstream_connect_timeout/1000;
	tv.tv_usec = (outnet->https_upstream_connect_timeout%1000)*1000;
	comm_timer_set(hc->connect_timer, &tv);
	doh_h2_log(VERB_QUERY, hc, "new connection, offer ALPN h2");
	return hc;
fail:
	if(hc->ssl)
		SSL_free((SSL*)hc->ssl);
	comm_point_delete(hc->cp);
	comm_timer_delete(hc->connect_timer);
	comm_timer_delete(hc->idle_timer);
	comm_timer_delete(hc->read_timer);
	comm_timer_delete(hc->ping_timer);
	comm_timer_delete(hc->write_timer);
	free(hc->outbuf);
	free(hc->key.tls_auth_name);
	free(hc);
	return NULL;
}

/** close one open HTTP/2 connection that has no queries, so that its
 * slot frees up (when the done timer frees it), as reuse_tcp closes its
 * oldest stream when the pool is full. Returns 0 if there is none. */
static int
doh_h2_close_idle(struct outside_network* outnet)
{
	struct doh_h2_conn* hc;
	for(hc = outnet->doh_h2_all; hc; hc = hc->all_next) {
		if(hc->state == doh_h2_open && hc->num_queries == 0 &&
			!doh_h2_has_waiter(hc)) {
			doh_h2_close(hc, "idle, slot needed for another "
				"server, close");
			return 1;
		}
	}
	return 0;
}

#endif /* USE_DOH_UPSTREAM_H2 */

void
outnet_doh_drain_all(struct outside_network* outnet)
{
#ifdef USE_DOH_UPSTREAM_H2
	/* new queries open new connections, with the current SSL_CTX;
	 * the streams in flight finish on the old ones. Connections that
	 * are still connecting are left to finish, their queries too.
	 * Closed connections are freed later, from doh_done_timer, and
	 * the unsent queries are dispatched again from there, so the
	 * list does not change under this loop. */
	struct doh_h2_conn* hc, *next;
	for(hc = outnet->doh_h2_all; hc; hc = next) {
		next = hc->all_next;
		if(hc->state != doh_h2_open)
			continue;
		doh_h2_drain(hc, "drain, the TLS configuration changed");
		doh_h2_move_unsent(hc);
		if(hc->num_queries == 0)
			doh_h2_close(hc, "drained, close");
	}
#else
	(void)outnet;
#endif
}

#ifdef USE_DOH_UPSTREAM_H2
/** memory of the HTTP/2 connections and the h1-only list */
static size_t
doh_h2_get_mem(struct outside_network* outnet)
{
	struct doh_h2_conn* hc;
	size_t s = 0;
	for(hc = outnet->doh_h2_all; hc; hc = hc->all_next) {
		s += sizeof(*hc) + strlen(hc->key.tls_auth_name) + 1;
		s += hc->out_cap + hc->mem;
		s += comm_point_get_mem(hc->cp);
		s += comm_timer_get_mem(hc->connect_timer);
		s += comm_timer_get_mem(hc->idle_timer);
		s += comm_timer_get_mem(hc->read_timer);
		s += comm_timer_get_mem(hc->ping_timer);
		s += comm_timer_get_mem(hc->write_timer);
	}
	if(outnet->doh_h1_only)
		s += outnet->doh_h1_only->count * (sizeof(struct doh_h1_only)
			+ 64);
	return s;
}

/** free an h1-only entry, for traverse_postorder */
static void
doh_h1_only_node_del(rbnode_type* node, void* ATTR_UNUSED(arg))
{
	struct doh_h1_only* e = (struct doh_h1_only*)node;
	free(e->key.tls_auth_name);
	free(e);
}

/* Unit test entry points: an HTTP/2 connection without socket or SSL,
 * whose bytes the test moves to and from an nghttp2 server session. */

struct doh_h2_conn*
doh_h2_test_conn_new(struct outside_network* outnet,
	struct serviced_query* sq)
{
	struct doh_h2_conn* hc = (struct doh_h2_conn*)calloc(1, sizeof(*hc));
	if(!hc)
		return NULL;
	hc->outnet = outnet;
	hc->fd = -1;
	doh_h2_key_set(&hc->key, sq);
	hc->key.tls_auth_name = strdup(sq->tls_auth_name);
	hc->node.key = &hc->key;
	hc->connect_timer = comm_timer_create(outnet->base,
		doh_h2_connect_timer_cb, hc);
	hc->idle_timer = comm_timer_create(outnet->base,
		doh_h2_idle_timer_cb, hc);
	hc->read_timer = comm_timer_create(outnet->base,
		doh_h2_read_timer_cb, hc);
	hc->ping_timer = comm_timer_create(outnet->base,
		doh_h2_ping_timer_cb, hc);
	hc->write_timer = comm_timer_create(outnet->base,
		doh_h2_write_timer_cb, hc);
	if(!hc->key.tls_auth_name || !hc->connect_timer || !hc->idle_timer ||
		!hc->read_timer || !hc->ping_timer || !hc->write_timer) {
		comm_timer_delete(hc->connect_timer);
		comm_timer_delete(hc->idle_timer);
		comm_timer_delete(hc->read_timer);
		comm_timer_delete(hc->ping_timer);
		comm_timer_delete(hc->write_timer);
		free(hc->key.tls_auth_name);
		free(hc);
		return NULL;
	}
	hc->state = doh_h2_handshake;
	hc->all_next = outnet->doh_h2_all;
	if(outnet->doh_h2_all)
		outnet->doh_h2_all->all_prev = hc;
	outnet->doh_h2_all = hc;
	(void)rbtree_insert(outnet->doh_h2_pool, &hc->node);
	hc->in_tree = 1;
	return hc;
}

int
doh_h2_test_attach(struct doh_h2_conn* hc, struct doh_query* doh)
{
	return doh_h2_attach(hc, doh);
}

int
doh_h2_test_open(struct doh_h2_conn* hc)
{
	if(!doh_h2_session_start(hc))
		return 0;
	doh_h2_after_io(hc, 0);
	return 1;
}

int
doh_h2_test_recv(struct doh_h2_conn* hc, const uint8_t* data, size_t len)
{
	nghttp2_ssize n;
	if(doh_h2_stale_kill(hc))
		return 0;
	if(!doh_h2_frame_scan(hc, data, len)) {
		doh_h2_kill(hc, NETEVENT_CLOSED);
		return 0;
	}
	n = nghttp2_session_mem_recv2(hc->session, data, len);
	if(n < 0) {
		doh_h2_kill(hc, NETEVENT_CLOSED);
		return 0;
	}
	doh_h2_after_io(hc, 0);
	return 1;
}

long
doh_h2_test_send(struct doh_h2_conn* hc, const uint8_t** data)
{
	if(doh_h2_stale_kill(hc) || !hc->session)
		return 0;
	return (long)nghttp2_session_mem_send2(hc->session, data);
}

void
doh_h2_test_cancel(struct doh_query* doh)
{
	struct doh_h2_conn* hc = doh->h2;
	doh_h2_detach(doh, 1);
	if(hc && hc->session && hc->state != doh_h2_dead)
		doh_h2_after_io(hc, 0);
}

void
doh_h2_test_conn_free(struct doh_h2_conn* hc)
{
	/* the test unlinks its queries first */
	hc->state = doh_h2_dead;
	doh_h2_conn_free(hc);
}

void
doh_h2_test_h1_only_set(struct doh_h2_conn* hc)
{
	doh_h1_only_set(hc);
}

int
doh_h2_test_h1_only(struct outside_network* outnet,
	struct serviced_query* sq)
{
	return doh_h1_only_check(outnet, sq);
}

int
doh_h2_test_has_room(struct doh_h2_conn* hc)
{
	return doh_h2_has_room(hc);
}

void
doh_h2_test_wait_add(struct doh_h2_conn* hc, struct doh_query* doh)
{
	doh_h2_wait_add(hc, doh);
}

int
doh_h2_test_dispatch(struct doh_query* doh)
{
	return doh_dispatch(doh, 0);
}

void
doh_h2_test_pool_remove(struct doh_h2_conn* hc)
{
	doh_h2_pool_remove(hc);
}

int
doh_h2_test_full_new_conn(struct doh_h2_conn* hc, int slot)
{
	return doh_h2_full_new_conn(hc, slot);
}
#endif /* USE_DOH_UPSTREAM_H2 */

#ifdef USE_DOH_UPSTREAM_H2
/** what doh_dispatch does with a query for the pooled HTTP/2 connection
 * hc, which is full: 1 if it takes a free slot for a new connection,
 * 0 if it waits for a stream on hc (doh_h2_room_freed) or a slot. Only
 * DOH_H2_MAX_STREAMS, our own limit, leads to a new connection: a server
 * that sets a lower MAX_CONCURRENT_STREAMS asks for no more streams, and
 * each new connection would send up to 100 before its SETTINGS are
 * known. A new connection replaces an open one in the pool; one that is
 * still connecting is not replaced, the second connection would have
 * the same pool key. At most DOH_H2_MAX_CONNS open connections to the
 * server: one server that holds its streams cannot take every slot,
 * and the response buffers for it stay bounded (DOH_H2_RESP_MAX each).
 * The walk is over the connections, at most one per slot. */
static int
doh_h2_full_new_conn(struct doh_h2_conn* hc, int slot)
{
	struct doh_h2_conn* c;
	int n = 0;
	if(!slot || hc->state != doh_h2_open ||
		hc->num_queries < DOH_H2_MAX_STREAMS)
		return 0;
	for(c = hc->outnet->doh_h2_all; c; c = c->all_next) {
		if(c->state == doh_h2_open &&
			doh_h2_key_cmp(&c->key, &hc->key) == 0)
			n++;
	}
	return n < DOH_H2_MAX_CONNS;
}
#endif

/** true if the query on the outnet wait list can leave it now: with a
 * free slot, or for a server with a pooled HTTP/2 connection, where it
 * attaches, takes a slot for a new connection, or goes to the wait list
 * of that connection. It must agree with doh_dispatch(doh, 1), or
 * doh_start_next puts a query back on the outnet wait list that it then
 * finds again, without end */
static int
doh_can_start(struct outside_network* outnet, struct doh_query* doh)
{
	int slot = outnet->doh_num_active < outnet->num_tcp;
#ifdef USE_DOH_UPSTREAM_H2
	if(!doh_h1_only_check(outnet, doh->sq) &&
		doh_h2_pool_find(outnet, doh->sq))
		return 1;
#else
	(void)doh;
#endif
	return slot;
}

/** start a doh query: on the pooled HTTP/2 connection to its server, on
 * a new connection when a slot is free, else on the outnet wait list.
 * When the pooled connection is full (doh_h2_has_room), the query waits
 * for a stream on the wait list of that connection, or a new connection
 * takes its place in the pool (doh_h2_full_new_conn); so the outnet wait
 * list only has queries that need a slot. With HTTP/1.1 (no h2 support,
 * or an h1-only server) every query takes a slot. from_wait: the query
 * comes from a wait list, the queries that wait there do not go first.
 * Returns 0 on failure. */
static int
doh_dispatch(struct doh_query* doh, int from_wait)
{
	struct outside_network* outnet = doh->outnet;
	int slot = outnet->doh_num_active < outnet->num_tcp &&
		(from_wait || !outnet->doh_wait_first);
	log_assert(doh->sq && !doh->h2 && !doh->cp && !doh->on_wait_list &&
		!doh->on_done_list);
#ifdef USE_DOH_UPSTREAM_H2
	if(!doh_h1_only_check(outnet, doh->sq)) {
		struct doh_h2_conn* hc = doh_h2_pool_find(outnet, doh->sq);
		if(hc && (!doh_h2_has_room(hc) ||
			(!from_wait && hc->w_first))) {
			if(!doh_h2_full_new_conn(hc, slot)) {
				doh_h2_wait_add(hc, doh);
				return 1;
			}
			/* its streams finish there; it closes when it
			 * has none left (doh_h2_after_io). The queries
			 * that wait for it go to the new one, from the
			 * outnet wait list (doh_h2_pool_remove) */
			doh_h2_log(VERB_QUERY, hc, "full, more queries go to "
				"a new connection");
			doh_h2_pool_remove(hc);
			hc = NULL;
		}
		if(!hc && slot) {
			hc = doh_h2_conn_create(outnet, doh->sq);
			if(!hc)
				return 0;
		}
		if(hc)
			return doh_h2_attach(hc, doh);
	}
#endif
	if(slot)
		return doh_start(doh);
	doh_wait_add(outnet, doh);
#ifdef USE_DOH_UPSTREAM_H2
	/* an idle HTTP/2 connection gives up its slot for the waiter */
	if(outnet->doh_num_active >= outnet->num_tcp)
		(void)doh_h2_close_idle(outnet);
#endif
	/* a slot is free, the queries before it start first; make sure
	 * that a start run comes */
	doh_schedule_start(outnet);
	return 1;
}

void
doh_done_timer_cb(void* arg)
{
	struct outside_network* outnet = (struct outside_network*)arg;
	struct doh_query* doh;
#ifdef USE_DOH_UPSTREAM_H2
	/* free dead connections first; that frees their slots for the
	 * queries that are dispatched again below */
	if(doh_h2_free_dead(outnet))
		doh_schedule_start(outnet);
#endif
	doh = outnet->doh_done_first;
	if(!doh)
		return;
	doh_done_unlink(outnet, doh);
	/* one per run; the rest after this one, on a clean stack, so that
	 * a delivery that starts or deletes queries is safe */
	if(outnet->doh_done_first) {
		struct timeval tv;
		memset(&tv, 0, sizeof(tv));
		comm_timer_set(outnet->doh_done_timer, &tv);
	}
	if(doh->done_requeue) {
		doh->done_requeue = 0;
		if(!doh_dispatch(doh, 1))
			doh_finish(doh, NETEVENT_CLOSED);
		return;
	}
	doh_finish(doh, doh->done_error);
}

/** Send serviced query over DNS-over-HTTPS, return false on initial
 * failure */
static int
serviced_doh_send(struct serviced_query* sq, sldns_buffer* buff)
{
	struct outside_network* outnet = sq->outnet;
	struct doh_query* doh;
	struct timeval tv;
	int vs, rtt, timeout;
	uint8_t edns_lame_known;
	size_t reqsize;
	if(outnet->want_to_quit)
		return 0;
	if(!sq->tls_auth_name || !outnet->sslctx || outnet->num_tcp == 0) {
		log_addr(VERB_OPS, "DNS-over-HTTPS needs a TLS authentication "
			"name, an SSL context and outgoing-num-tcp > 0 (with "
			"do-tcp: yes); not sent to", &sq->addr, sq->addrlen);
		return 0;
	}
#ifdef HAVE_SSL
	if(!(SSL_CTX_get_verify_mode((SSL_CTX*)outnet->sslctx)&
		SSL_VERIFY_PEER)) {
		log_err("DNS-over-HTTPS needs tls-cert-bundle or "
			"tls-system-cert, to verify the server");
		return 0;
	}
#endif
	if(!infra_host(outnet->infra, &sq->addr, sq->addrlen, sq->zone,
		sq->zonelen, *outnet->now_secs, &vs, &edns_lame_known, &rtt))
		return 0;
	sq->last_rtt = rtt;
	sq->status = serviced_query_DOH;
	/* EDNS and padding; the ID is already 0, as RFC 8484 section 4.1
	 * recommends, and this path never assigns one */
	serviced_encode(sq, buff, vs != -1);
	sq->last_sent_time = *outnet->now_tv;
	timeout = doh_query_timeout(rtt, outnet->tcp_auth_query_timeout);

	doh = (struct doh_query*)calloc(1, sizeof(*doh));
	if(!doh) {
		log_err("DNS-over-HTTPS: out of memory");
		return 0;
	}
	doh->outnet = outnet;
	doh->age = -1;
	reqsize = sldns_buffer_limit(buff) + 512 + strlen(sq->tls_auth_name) +
		strlen(sq->https_path) + (outnet->doh_user_agent?
		strlen(outnet->doh_user_agent):0);
	doh->req = sldns_buffer_new(reqsize);
	doh->timer = comm_timer_create(outnet->base, doh_timer_cb, doh);
	doh->connect_timer = comm_timer_create(outnet->base,
		doh_connect_timer_cb, doh);
	doh->fail_timer = comm_timer_create(outnet->base, doh_fail_timer_cb,
		doh);
	if(!doh->req || !doh->timer || !doh->connect_timer ||
		!doh->fail_timer) {
		log_err("DNS-over-HTTPS: out of memory");
		comm_timer_delete(doh->timer);
		comm_timer_delete(doh->connect_timer);
		comm_timer_delete(doh->fail_timer);
		sldns_buffer_free(doh->req);
		free(doh);
		return 0;
	}
	if(!doh_build_request(doh->req, sq->tls_auth_name,
		(int)ntohs(((struct sockaddr_in*)&sq->addr)->sin_port),
		sq->https_path,
		sldns_buffer_begin(buff), sldns_buffer_limit(buff),
		outnet->doh_user_agent)) {
		log_err("DNS-over-HTTPS: could not build the request for "
			"https://%s%s", sq->tls_auth_name, sq->https_path);
		comm_timer_delete(doh->timer);
		comm_timer_delete(doh->connect_timer);
		comm_timer_delete(doh->fail_timer);
		sldns_buffer_free(doh->req);
		free(doh);
		return 0;
	}
	/* the DNS message is the end of the request, the HTTP/2 body */
	doh->msglen = sldns_buffer_limit(buff);
	doh->msg = sldns_buffer_at(doh->req, sldns_buffer_limit(doh->req) -
		doh->msglen);
	doh->sq = sq;
	sq->pending = doh;
	doh_all_link(outnet, doh);
	/* absolute deadline; time on the wait list counts against it */
	doh->deadline = *outnet->now_tv;
	doh->deadline.tv_sec += timeout/1000;
	doh->deadline.tv_usec += (timeout%1000)*1000;
	if(doh->deadline.tv_usec >= 1000000) {
		doh->deadline.tv_sec++;
		doh->deadline.tv_usec -= 1000000;
	}
	tv.tv_sec = timeout/1000;
	tv.tv_usec = (timeout%1000)*1000;
	comm_timer_set(doh->timer, &tv);

	if(!doh_dispatch(doh, 0)) {
		doh->sq = NULL;
		sq->pending = NULL;
		doh_query_free(doh);
		return 0;
	}
	return 1;
}

/* see if packet is edns malformed; got zeroes at start.
 * This is from servers that return malformed packets to EDNS0 queries,
 * but they return good packets for nonEDNS0 queries.
 * We try to detect their output; without resorting to a full parse or
 * check for too many bytes after the end of the packet. */
static int
packet_edns_malformed(struct sldns_buffer* buf, int qtype)
{
	size_t len;
	if(sldns_buffer_limit(buf) < LDNS_HEADER_SIZE)
		return 1; /* malformed */
	/* they have NOERROR rcode, 1 answer. */
	if(LDNS_RCODE_WIRE(sldns_buffer_begin(buf)) != LDNS_RCODE_NOERROR)
		return 0;
	/* one query (to skip) and answer records */
	if(LDNS_QDCOUNT(sldns_buffer_begin(buf)) != 1 ||
		LDNS_ANCOUNT(sldns_buffer_begin(buf)) == 0)
		return 0;
	/* skip qname */
	len = dname_valid(sldns_buffer_at(buf, LDNS_HEADER_SIZE),
		sldns_buffer_limit(buf)-LDNS_HEADER_SIZE);
	if(len == 0)
		return 0;
	if(len == 1 && qtype == 0)
		return 0; /* we asked for '.' and type 0 */
	/* and then 4 bytes (type and class of query) */
	if(sldns_buffer_limit(buf) < LDNS_HEADER_SIZE + len + 4 + 3)
		return 0;

	/* and start with 11 zeroes as the answer RR */
	/* so check the qtype of the answer record, qname=0, type=0 */
	if(sldns_buffer_at(buf, LDNS_HEADER_SIZE+len+4)[0] == 0 &&
	   sldns_buffer_at(buf, LDNS_HEADER_SIZE+len+4)[1] == 0 &&
	   sldns_buffer_at(buf, LDNS_HEADER_SIZE+len+4)[2] == 0)
		return 1;
	return 0;
}

int 
serviced_udp_callback(struct comm_point* c, void* arg, int error,
        struct comm_reply* rep)
{
	struct serviced_query* sq = (struct serviced_query*)arg;
	struct outside_network* outnet = sq->outnet;
	struct timeval now = *sq->outnet->now_tv;
#ifdef USE_DNSTAP
	struct pending* p = (struct pending*)sq->pending;
#endif

	sq->pending = NULL; /* removed after callback */
	if(error == NETEVENT_TIMEOUT) {
		if(sq->status == serviced_query_UDP_EDNS && sq->last_rtt < 5000 &&
		   (serviced_query_udp_size(sq, serviced_query_UDP_EDNS_FRAG) < serviced_query_udp_size(sq, serviced_query_UDP_EDNS))) {
			/* fallback to 1472/1232 */
			sq->status = serviced_query_UDP_EDNS_FRAG;
			log_name_addr(VERB_ALGO, "try edns1xx2", sq->qbuf+10,
				&sq->addr, sq->addrlen);
			if(!serviced_udp_send(sq, c->buffer)) {
				serviced_callbacks(sq, NETEVENT_CLOSED, c, rep);
			}
			return 0;
		}
		if(sq->status == serviced_query_UDP_EDNS_FRAG) {
			/* fragmentation size did not fix it */
			sq->status = serviced_query_UDP_EDNS;
		}
		sq->retry++;
		if(!infra_rtt_update(outnet->infra, &sq->addr, sq->addrlen,
			sq->zone, sq->zonelen, sq->qtype, -1, sq->last_rtt,
			(time_t)now.tv_sec))
			log_err("out of memory in UDP exponential backoff");
		if(sq->retry < OUTBOUND_UDP_RETRY) {
			log_name_addr(VERB_ALGO, "retry query", sq->qbuf+10,
				&sq->addr, sq->addrlen);
			if(!serviced_udp_send(sq, c->buffer)) {
				serviced_callbacks(sq, NETEVENT_CLOSED, c, rep);
			}
			return 0;
		}
	}
	if(error != NETEVENT_NOERROR) {
		/* udp returns error (due to no ID or interface available) */
		serviced_callbacks(sq, error, c, rep);
		return 0;
	}
#ifdef USE_DNSTAP
	/*
	 * sending src (local service)/dst (upstream) addresses over DNSTAP
	 */
	if(error == NETEVENT_NOERROR && outnet->dtenv && p->pc &&
		(outnet->dtenv->log_resolver_response_messages ||
		outnet->dtenv->log_forwarder_response_messages)) {
		log_addr(VERB_ALGO, "response from upstream", &sq->addr, sq->addrlen);
		log_addr(VERB_ALGO, "to local addr", &p->pc->pif->addr,
			p->pc->pif->addrlen);
		dt_msg_send_outside_response(outnet->dtenv, &sq->addr,
			&p->pc->pif->addr, c->type, c->ssl, sq->zone, sq->zonelen,
			sq->qbuf, sq->qbuflen, &sq->last_sent_time,
			sq->outnet->now_tv, c->buffer);
	}
#endif
	if( (sq->status == serviced_query_UDP_EDNS 
		||sq->status == serviced_query_UDP_EDNS_FRAG)
		&& (LDNS_RCODE_WIRE(sldns_buffer_begin(c->buffer)) 
			== LDNS_RCODE_FORMERR || LDNS_RCODE_WIRE(
			sldns_buffer_begin(c->buffer)) == LDNS_RCODE_NOTIMPL
		    || packet_edns_malformed(c->buffer, sq->qtype)
			)) {
		/* try to get an answer by falling back without EDNS */
		verbose(VERB_ALGO, "serviced query: attempt without EDNS");
		sq->status = serviced_query_UDP_EDNS_fallback;
		sq->retry = 0;
		if(!serviced_udp_send(sq, c->buffer)) {
			serviced_callbacks(sq, NETEVENT_CLOSED, c, rep);
		}
		return 0;
	} else if(sq->status == serviced_query_UDP_EDNS && 
		!sq->edns_lame_known) {
		/* now we know that edns queries received answers store that */
		log_addr(VERB_ALGO, "serviced query: EDNS works for",
			&sq->addr, sq->addrlen);
		if(!infra_edns_update(outnet->infra, &sq->addr, sq->addrlen, 
			sq->zone, sq->zonelen, 0, (time_t)now.tv_sec)) {
			log_err("Out of memory caching edns works");
		}
		sq->edns_lame_known = 1;
	} else if(sq->status == serviced_query_UDP_EDNS_fallback &&
		!sq->edns_lame_known && (LDNS_RCODE_WIRE(
		sldns_buffer_begin(c->buffer)) == LDNS_RCODE_NOERROR || 
		LDNS_RCODE_WIRE(sldns_buffer_begin(c->buffer)) == 
		LDNS_RCODE_NXDOMAIN || LDNS_RCODE_WIRE(sldns_buffer_begin(
		c->buffer)) == LDNS_RCODE_YXDOMAIN)) {
		/* the fallback produced a result that looks promising, note
		 * that this server should be approached without EDNS */
		/* only store noEDNS in cache if domain is noDNSSEC */
		if(!sq->want_dnssec) {
		  log_addr(VERB_ALGO, "serviced query: EDNS fails for",
			&sq->addr, sq->addrlen);
		  if(!infra_edns_update(outnet->infra, &sq->addr, sq->addrlen,
			sq->zone, sq->zonelen, -1, (time_t)now.tv_sec)) {
			log_err("Out of memory caching no edns for host");
		  }
		} else {
		  log_addr(VERB_ALGO, "serviced query: EDNS fails, but "
			"not stored because need DNSSEC for", &sq->addr,
			sq->addrlen);
		}
		sq->status = serviced_query_UDP;
	}
	if(now.tv_sec > sq->last_sent_time.tv_sec ||
		(now.tv_sec == sq->last_sent_time.tv_sec &&
		now.tv_usec > sq->last_sent_time.tv_usec)) {
		/* convert from microseconds to milliseconds */
		int roundtime = ((int)(now.tv_sec - sq->last_sent_time.tv_sec))*1000
		  + ((int)now.tv_usec - (int)sq->last_sent_time.tv_usec)/1000;
		verbose(VERB_ALGO, "measured roundtrip at %d msec", roundtime);
		log_assert(roundtime >= 0);
		/* in case the system hibernated, do not enter a huge value,
		 * above this value gives trouble with server selection */
		if(roundtime < 60000) {
		    if(!infra_rtt_update(outnet->infra, &sq->addr, sq->addrlen, 
			sq->zone, sq->zonelen, sq->qtype, roundtime,
			sq->last_rtt, (time_t)now.tv_sec))
			log_err("out of memory noting rtt.");
		}
	}
	/* perform TC flag check and TCP fallback after updating our
	 * cache entries for EDNS status and RTT times */
	if(LDNS_TC_WIRE(sldns_buffer_begin(c->buffer))) {
		/* fallback to TCP */
		/* this discards partial UDP contents */
		if(sq->status == serviced_query_UDP_EDNS ||
			sq->status == serviced_query_UDP_EDNS_FRAG ||
			sq->status == serviced_query_UDP_EDNS_fallback)
			/* if we have unfinished EDNS_fallback, start again */
			sq->status = serviced_query_TCP_EDNS;
		else	sq->status = serviced_query_TCP;
		serviced_tcp_initiate(sq, c->buffer);
		return 0;
	}
	/* yay! an answer */
	serviced_callbacks(sq, error, c, rep);
	return 0;
}

struct serviced_query* 
outnet_serviced_query(struct outside_network* outnet,
	struct query_info* qinfo, uint16_t flags, int dnssec, int want_dnssec,
	int nocaps, int check_ratelimit, int tcp_upstream, int ssl_upstream,
	char* tls_auth_name, char* https_path,
	struct sockaddr_storage* addr, socklen_t addrlen,
	uint8_t* zone, size_t zonelen, struct module_qstate* qstate,
	comm_point_callback_type* callback, void* callback_arg,
	sldns_buffer* buff, struct module_env* env, int* was_ratelimited,
	int* ratelimit_incremented)
{
	struct serviced_query* sq;
	struct service_callback* cb;
	struct edns_string_addr* client_string_addr;
	struct regional* region;
	struct edns_option* backed_up_opt_list = qstate->edns_opts_back_out;
	struct edns_option* per_upstream_opt_list = NULL;
	time_t timenow = 0;

	if(https_path) {
		/* DNS-over-HTTPS is TLS: use the TLS padding, timeout and
		 * RTT paths; never plain TCP */
		ssl_upstream = 1;
		tcp_upstream = 0;
		if(!tls_auth_name) {
			/* the name is needed for SNI, certificate checks and
			 * the Host header; never send without it. This can
			 * happen when a forward-first zone falls back to
			 * addresses from the cache. */
			log_addr(VERB_QUERY, "DNS-over-HTTPS upstream has no "
				"authentication name, not sent to", addr,
				addrlen);
			return NULL;
		}
	}

	/* If we have an already populated EDNS option list make a copy since
	 * we may now add upstream specific EDNS options. */
	/* Use a region that could be attached to a serviced_query, if it needs
	 * to be created. If an existing one is found then this region will be
	 * destroyed here. */
	region = alloc_reg_obtain(env->alloc);
	if(!region) return NULL;
	if(qstate->edns_opts_back_out) {
		per_upstream_opt_list = edns_opt_copy_region(
			qstate->edns_opts_back_out, region);
		if(!per_upstream_opt_list) {
			alloc_reg_release(env->alloc, region);
			return NULL;
		}
		qstate->edns_opts_back_out = per_upstream_opt_list;
	}

	if(!inplace_cb_query_call(env, qinfo, flags, addr, addrlen, zone,
		zonelen, qstate, region)) {
		alloc_reg_release(env->alloc, region);
		return NULL;
	}
	/* Restore the option list; we can explicitly use the copied one from
	 * now on. */
	per_upstream_opt_list = qstate->edns_opts_back_out;
	qstate->edns_opts_back_out = backed_up_opt_list;

	if((client_string_addr = edns_string_addr_lookup(
		&env->edns_strings->client_strings, addr, addrlen))) {
		edns_opt_list_append(&per_upstream_opt_list,
			env->edns_strings->client_string_opcode,
			client_string_addr->string_len,
			client_string_addr->string, region);
	}

	serviced_gen_query(buff, qinfo->qname, qinfo->qname_len, qinfo->qtype,
		qinfo->qclass, flags);
	sq = lookup_serviced(outnet, buff, dnssec, addr, addrlen,
		per_upstream_opt_list, tcp_upstream, ssl_upstream,
		tls_auth_name, https_path);
	if(!sq) {
		/* Check ratelimit only for new serviced_query */
		if(check_ratelimit) {
			timenow = *env->now;
			if(!infra_ratelimit_inc(env->infra_cache, zone,
				zonelen, timenow, env->cfg->ratelimit_backoff,
				&qstate->qinfo,
				qstate->mesh_info->reply_list
					?&qstate->mesh_info->reply_list->query_reply
					:NULL)) {
				/* Can we pass through with slip factor? */
				if(env->cfg->ratelimit_factor == 0 ||
					ub_random_max(env->rnd,
					env->cfg->ratelimit_factor) != 1) {
					*was_ratelimited = 1;
					alloc_reg_release(env->alloc, region);
					return NULL;
				}
				log_nametypeclass(VERB_ALGO,
					"ratelimit allowed through for "
					"delegation point", zone,
					LDNS_RR_TYPE_NS, LDNS_RR_CLASS_IN);
			}
			*ratelimit_incremented = 1;
		}
		/* make new serviced query entry */
		sq = serviced_create(outnet, buff, dnssec, want_dnssec, nocaps,
			tcp_upstream, ssl_upstream, tls_auth_name, https_path,
			addr, addrlen, zone, zonelen, (int)qinfo->qtype,
			per_upstream_opt_list,
			( ssl_upstream && env->cfg->pad_queries
			? env->cfg->pad_queries_block_size : 0 ),
			env->alloc, region);
		if(!sq) {
			if(check_ratelimit) {
				infra_ratelimit_dec(env->infra_cache,
					zone, zonelen, timenow);
			}
			return NULL;
		}
		if(!(cb = (struct service_callback*)regional_alloc(
			sq->region, sizeof(*cb)))) {
			if(check_ratelimit) {
				infra_ratelimit_dec(env->infra_cache,
					zone, zonelen, timenow);
			}
			(void)rbtree_delete(outnet->serviced, sq);
			serviced_node_del(&sq->node, NULL);
			return NULL;
		}
		/* No network action at this point; it will be invoked with the
		 * serviced_query timer instead to run outside of the mesh. */
	} else {
		/* We don't need this region anymore. */
		alloc_reg_release(env->alloc, region);
		/* duplicate entries are included in the callback list, because
		 * there is a counterpart registration by our caller that needs
		 * to be doubly-removed (with callbacks perhaps). */
		if(!(cb = (struct service_callback*)regional_alloc(
			sq->region, sizeof(*cb)))) {
			return NULL;
		}
	}
	/* add callback to list of callbacks */
	cb->cb = callback;
	cb->cb_arg = callback_arg;
	cb->next = sq->cblist;
	sq->cblist = cb;
	return sq;
}

/** remove callback from list */
static void
callback_list_remove(struct serviced_query* sq, void* cb_arg)
{
	struct service_callback** pp = &sq->cblist;
	while(*pp) {
		if((*pp)->cb_arg == cb_arg) {
			struct service_callback* del = *pp;
			*pp = del->next;
			return;
		}
		pp = &(*pp)->next;
	}
}

void outnet_serviced_query_stop(struct serviced_query* sq, void* cb_arg)
{
	if(!sq)
		return;
	callback_list_remove(sq, cb_arg);
	/* if callbacks() routine scheduled deletion, let it do that */
	if(!sq->cblist && !sq->busy && !sq->to_be_deleted) {
		(void)rbtree_delete(sq->outnet->serviced, sq);
		serviced_delete(sq);
	}
}

/** create fd to send to this destination */
static int
fd_for_dest(struct outside_network* outnet, struct sockaddr_storage* to_addr,
	socklen_t to_addrlen)
{
	struct sockaddr_storage* addr;
	socklen_t addrlen;
	int i, try, dscp;
	struct port_if* pif;

	/* create fd */
	dscp = outnet->ip_dscp;
	for(try = 0; try<1000; try++) {
		int port = 0;
#ifndef DISABLE_EXPLICIT_PORT_RANDOMISATION
		int reused = 0;
#endif
		int freebind = 0;
		int noproto = 0;
		int inuse = 0;
		int fd = -1;

		/* select interface */
		if(addr_is_ip6(to_addr, to_addrlen)) {
			if(outnet->num_ip6 == 0) {
				char to[64];
				addr_to_str(to_addr, to_addrlen, to, sizeof(to));
				verbose(VERB_QUERY, "need ipv6 to send, but no ipv6 outgoing interfaces, for %s", to);
				return -1;
			}
			i = ub_random_max(outnet->rnd, outnet->num_ip6);
			pif = &outnet->ip6_ifs[i];
		} else {
			if(outnet->num_ip4 == 0) {
				char to[64];
				addr_to_str(to_addr, to_addrlen, to, sizeof(to));
				verbose(VERB_QUERY, "need ipv4 to send, but no ipv4 outgoing interfaces, for %s", to);
				return -1;
			}
			i = ub_random_max(outnet->rnd, outnet->num_ip4);
			pif = &outnet->ip4_ifs[i];
		}
		addr = &pif->addr;
		addrlen = pif->addrlen;
#ifndef DISABLE_EXPLICIT_PORT_RANDOMISATION
		if(!shared_ports_fetch_random(outnet->shared_ports,
			pif->shpif, outnet->rnd, 0, pif->inuse,
			&port, &reused)) {
			/* try again, perhaps another interface. */
			continue;
		}
		if(reused) {
			log_assert(port < pif->inuse);
			port = pif->out[port]->number;
		}
#else
		port = 0;
#endif
		if(addr_is_ip6(to_addr, to_addrlen)) {
			struct sockaddr_in6 sa = *(struct sockaddr_in6*)addr;
			sa.sin6_port = (in_port_t)htons((uint16_t)port);
			fd = create_udp_sock(AF_INET6, SOCK_DGRAM,
				(struct sockaddr*)&sa, addrlen, 1, &inuse, &noproto,
				0, 0, 0, NULL, 0, freebind, 0, dscp);
		} else {
			struct sockaddr_in* sa = (struct sockaddr_in*)addr;
			sa->sin_port = (in_port_t)htons((uint16_t)port);
			fd = create_udp_sock(AF_INET, SOCK_DGRAM, 
				(struct sockaddr*)addr, addrlen, 1, &inuse, &noproto,
				0, 0, 0, NULL, 0, freebind, 0, dscp);
		}
#ifndef DISABLE_EXPLICIT_PORT_RANDOMISATION
		if(!reused) {
			/* Return the port to the pool, since the caller does
			 * not keep track of it, also have done fd, and bind. */
			shared_ports_return_port(outnet->shared_ports,
				pif->shpif, port);
		}
#endif
		if(fd != -1) {
			return fd;
		}
		if(!inuse) {
			return -1;
		}
	}
	/* too many tries */
	log_err("cannot send probe, ports are in use");
	return -1;
}

struct comm_point*
outnet_comm_point_for_udp(struct outside_network* outnet,
	comm_point_callback_type* cb, void* cb_arg,
	struct sockaddr_storage* to_addr, socklen_t to_addrlen)
{
	struct comm_point* cp;
	int fd = fd_for_dest(outnet, to_addr, to_addrlen);
	if(fd == -1) {
		return NULL;
	}
	cp = comm_point_create_udp(outnet->base, fd, outnet->udp_buff, 0,
		cb, cb_arg, NULL);
	if(!cp) {
		log_err("malloc failure");
		close(fd);
		return NULL;
	}
	return cp;
}

/** setup SSL for comm point */
static int
setup_comm_ssl(struct comm_point* cp, struct outside_network* outnet,
	int fd, char* host)
{
	cp->ssl = outgoing_ssl_fd(outnet->sslctx, fd);
	if(!cp->ssl) {
		log_err("cannot create SSL object");
		return 0;
	}
#ifdef USE_WINSOCK
	comm_point_tcp_win_bio_cb(cp, cp->ssl);
#endif
	cp->ssl_shake_state = comm_ssl_shake_write;
	/* https verification */
#ifdef HAVE_SSL
	if(outnet->tls_use_sni) {
		(void)SSL_set_tlsext_host_name(cp->ssl, host);
	}
#endif
#ifdef HAVE_SSL_SET1_DNSNAME
	if((SSL_CTX_get_verify_mode(outnet->sslctx)&SSL_VERIFY_PEER)) {
		/* because we set SSL_VERIFY_PEER, in netevent in
		 * ssl_handshake, it'll check if the certificate
		 * verification has succeeded */
		/* SSL_VERIFY_PEER is set on the sslctx */
		/* and the certificates to verify with are loaded into
		 * it with SSL_load_verify_locations or
		 * SSL_CTX_set_default_verify_paths */
		/* setting the hostname makes openssl verify the
		 * host name in the x509 certificate in the
		 * SSL connection*/
		struct sockaddr_storage tmpaddr;
		socklen_t tmpaddrlen = (socklen_t)sizeof(tmpaddr);
		if(ipstrtoaddr(host, UNBOUND_DNS_PORT, &tmpaddr, &tmpaddrlen)) {
			if(!SSL_set1_ipaddr(cp->ssl, host)) {
				log_err("SSL_set1_ipaddr failed");
				return 0;
			}
		} else {
			if(!SSL_set1_dnsname(cp->ssl, host)) {
				log_err("SSL_set1_dnsname failed");
				return 0;
			}
		}
	}
#elif defined(HAVE_SSL_SET1_HOST)
	if((SSL_CTX_get_verify_mode(outnet->sslctx)&SSL_VERIFY_PEER)) {
		/* because we set SSL_VERIFY_PEER, in netevent in
		 * ssl_handshake, it'll check if the certificate
		 * verification has succeeded */
		/* SSL_VERIFY_PEER is set on the sslctx */
		/* and the certificates to verify with are loaded into
		 * it with SSL_load_verify_locations or
		 * SSL_CTX_set_default_verify_paths */
		/* setting the hostname makes openssl verify the
		 * host name in the x509 certificate in the
		 * SSL connection*/
		if(!SSL_set1_host(cp->ssl, host)) {
			log_err("SSL_set1_host failed");
			return 0;
		}
	}
#elif defined(HAVE_X509_VERIFY_PARAM_SET1_HOST)
	/* openssl 1.0.2 has this function that can be used for
	 * set1_host like verification */
	if((SSL_CTX_get_verify_mode(outnet->sslctx)&SSL_VERIFY_PEER)) {
		X509_VERIFY_PARAM* param = SSL_get0_param(cp->ssl);
#  ifdef X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS
		X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
#  endif
		if(!X509_VERIFY_PARAM_set1_host(param, host, strlen(host))) {
			log_err("X509_VERIFY_PARAM_set1_host failed");
			return 0;
		}
	}
#else
	(void)host;
#endif /* HAVE_SSL_SET1_HOST */
	return 1;
}

struct comm_point*
outnet_comm_point_for_tcp(struct outside_network* outnet,
	comm_point_callback_type* cb, void* cb_arg,
	struct sockaddr_storage* to_addr, socklen_t to_addrlen,
	sldns_buffer* query, int timeout, int ssl, char* host)
{
	struct comm_point* cp;
	int fd = outnet_get_tcp_fd(to_addr, to_addrlen, outnet->tcp_mss,
		outnet->ip_dscp, ssl);
	if(fd == -1) {
		return 0;
	}
	fd_set_nonblock(fd);
	if(!outnet_tcp_connect(fd, to_addr, to_addrlen)) {
		/* outnet_tcp_connect has closed fd on error for us */
		return 0;
	}
	cp = comm_point_create_tcp_out(outnet->base, 65552, cb, cb_arg);
	if(!cp) {
		log_err("malloc failure");
		close(fd);
		return 0;
	}
	cp->repinfo.remote_addrlen = to_addrlen;
	memcpy(&cp->repinfo.remote_addr, to_addr, to_addrlen);

	/* setup for SSL (if needed) */
	if(ssl) {
		if(!setup_comm_ssl(cp, outnet, fd, host)) {
			log_err("cannot setup XoT");
			comm_point_delete(cp);
			return NULL;
		}
	}

	/* set timeout on TCP connection */
	comm_point_start_listening(cp, fd, timeout);
	/* copy scratch buffer to cp->buffer */
	sldns_buffer_copy(cp->buffer, query);
	return cp;
}

/** setup the User-Agent HTTP header based on http-user-agent configuration */
static void
setup_http_user_agent(sldns_buffer* buf, struct config_file* cfg)
{
	if(cfg->hide_http_user_agent) return;
	if(cfg->http_user_agent==NULL || cfg->http_user_agent[0] == 0) {
		sldns_buffer_printf(buf, "User-Agent: %s/%s\r\n", PACKAGE_NAME,
			PACKAGE_VERSION);
	} else {
		sldns_buffer_printf(buf, "User-Agent: %s\r\n", cfg->http_user_agent);
	}
}

/** setup http request headers in buffer for sending query to destination */
static int
setup_http_request(sldns_buffer* buf, char* host, char* path,
	struct config_file* cfg, const char* etag)
{
	sldns_buffer_clear(buf);
	sldns_buffer_printf(buf, "GET /%s HTTP/1.1\r\n", path);
	sldns_buffer_printf(buf, "Host: %s\r\n", host);
	if (etag) {
		verbose(VERB_ALGO, "sending along ETag %s in http request", etag);
		sldns_buffer_printf(buf, "If-None-Match: %s\r\n", etag);
	}
	setup_http_user_agent(buf, cfg);
	/* We do not really do multiple queries per connection,
	 * but this header setting is also not needed.
	 * sldns_buffer_printf(buf, "Connection: close\r\n") */
	sldns_buffer_printf(buf, "\r\n");
	if(sldns_buffer_position(buf)+10 > sldns_buffer_capacity(buf))
		return 0; /* somehow buffer too short, but it is about 60K
		and the request is only a couple bytes long. */
	sldns_buffer_flip(buf);
	return 1;
}

struct comm_point*
outnet_comm_point_for_http(struct outside_network* outnet,
	comm_point_callback_type* cb, void* cb_arg,
	struct sockaddr_storage* to_addr, socklen_t to_addrlen, int timeout,
	int ssl, char* host, char* path, struct config_file* cfg, char* etag)
{
	/* cp calls cb with err=NETEVENT_DONE when transfer is done */
	struct comm_point* cp;
	int fd = outnet_get_tcp_fd(to_addr, to_addrlen, outnet->tcp_mss,
		outnet->ip_dscp, ssl);
	if(fd == -1) {
		return 0;
	}
	fd_set_nonblock(fd);
	if(!outnet_tcp_connect(fd, to_addr, to_addrlen)) {
		/* outnet_tcp_connect has closed fd on error for us */
		return 0;
	}
	cp = comm_point_create_http_out(outnet->base,
		sldns_buffer_capacity(outnet->udp_buff), cb, cb_arg,
		outnet->udp_buff);
	if(!cp) {
		log_err("malloc failure");
		close(fd);
		return 0;
	}
	cp->repinfo.remote_addrlen = to_addrlen;
	memcpy(&cp->repinfo.remote_addr, to_addr, to_addrlen);

	/* setup for SSL (if needed) */
	if(ssl) {
		if(!setup_comm_ssl(cp, outnet, fd, host)) {
			log_err("cannot setup https");
			comm_point_delete(cp);
			return NULL;
		}
	}

	/* set timeout on TCP connection */
	comm_point_start_listening(cp, fd, timeout);

	/* setup http request in cp->buffer */
	if(!setup_http_request(cp->buffer, host, path, cfg, etag)) {
		log_err("error setting up http request");
		comm_point_delete(cp);
		return NULL;
	}
	return cp;
}

struct comm_point*
outnet_comm_point_for_http_req(struct outside_network* outnet,
	comm_point_callback_type* cb, void* cb_arg,
	struct sockaddr_storage* to_addr, socklen_t to_addrlen, int timeout,
	char* host, uint8_t* req, size_t req_len, struct port_if** pi)
{
	/* like outnet_comm_point_for_http, always over TLS, with the
	 * caller's request in place of setup_http_request */
	struct comm_point* cp;
	int fd = outnet_get_tcp_fd(to_addr, to_addrlen, outnet->tcp_mss,
		outnet->ip_dscp, 1);
	if(fd == -1) {
		return NULL;
	}
	/* the outgoing-interface, as for DNS-over-TLS */
	if(!outnet_bind_outgoing_tcp(outnet, to_addr, to_addrlen, fd, pi)) {
		/* it has closed fd */
		return NULL;
	}
	fd_set_nonblock(fd);
	if(!outnet_tcp_connect(fd, to_addr, to_addrlen)) {
		/* outnet_tcp_connect has closed fd on error for us */
		return NULL;
	}
	cp = comm_point_create_http_out(outnet->base,
		sldns_buffer_capacity(outnet->udp_buff), cb, cb_arg,
		outnet->udp_buff);
	if(!cp) {
		log_err("malloc failure");
		sock_close(fd);
		return NULL;
	}
	cp->repinfo.remote_addrlen = to_addrlen;
	memcpy(&cp->repinfo.remote_addr, to_addr, to_addrlen);
	/* the comm point owns the fd only after start_listening, so close
	 * it on the failures before that */
	if(!setup_comm_ssl(cp, outnet, fd, host)) {
		log_err("cannot setup https");
		comm_point_delete(cp);
		sock_close(fd);
		return NULL;
	}
	if(req_len > sldns_buffer_capacity(cp->buffer)) {
		log_err("http request too large for the buffer");
		comm_point_delete(cp);
		sock_close(fd);
		return NULL;
	}
	sldns_buffer_clear(cp->buffer);
	sldns_buffer_write(cp->buffer, req, req_len);
	sldns_buffer_flip(cp->buffer);
	/* set timeout on TCP connection */
	comm_point_start_listening(cp, fd, timeout);
	return cp;
}

/** get memory used by waiting tcp entry (in use or not) */
static size_t
waiting_tcp_get_mem(struct waiting_tcp* w)
{
	size_t s;
	if(!w) return 0;
	s = sizeof(*w) + w->pkt_len;
	if(w->timer)
		s += comm_timer_get_mem(w->timer);
	return s;
}

/** get memory used by port if */
static size_t
if_get_mem(struct port_if* pif)
{
	size_t s;
	int i;
	s = sizeof(*pif) + sizeof(struct port_comm*)*pif->maxout;
	for(i=0; i<pif->inuse; i++)
		s += sizeof(*pif->out[i]) + 
			comm_point_get_mem(pif->out[i]->cp);
	return s;
}

/** get memory used by waiting udp */
static size_t
waiting_udp_get_mem(struct pending* w)
{
	size_t s;
	s = sizeof(*w) + comm_timer_get_mem(w->timer) + w->pkt_len;
	return s;
}

size_t outnet_get_mem(struct outside_network* outnet)
{
	size_t i;
	int k;
	struct waiting_tcp* w;
	struct pending* u;
	struct serviced_query* sq;
	struct service_callback* sb;
	struct port_comm* pc;
	struct doh_query* doh;
	size_t s = sizeof(*outnet) + sizeof(*outnet->base) + 
		sizeof(*outnet->udp_buff) + 
		sldns_buffer_capacity(outnet->udp_buff);
	/* second buffer is not ours */
	for(pc = outnet->unused_fds; pc; pc = pc->next) {
		s += sizeof(*pc) + comm_point_get_mem(pc->cp);
	}
	for(k=0; k<outnet->num_ip4; k++)
		s += if_get_mem(&outnet->ip4_ifs[k]);
	for(k=0; k<outnet->num_ip6; k++)
		s += if_get_mem(&outnet->ip6_ifs[k]);
	for(u=outnet->udp_wait_first; u; u=u->next_waiting)
		s += waiting_udp_get_mem(u);
	
	s += sizeof(struct pending_tcp*)*outnet->num_tcp;
	for(i=0; i<outnet->num_tcp; i++) {
		s += sizeof(struct pending_tcp);
		s += comm_point_get_mem(outnet->tcp_conns[i]->c);
		if(outnet->tcp_conns[i]->query)
			s += waiting_tcp_get_mem(outnet->tcp_conns[i]->query);
	}
	for(w=outnet->tcp_wait_first; w; w = w->next_waiting)
		s += waiting_tcp_get_mem(w);
	s += sizeof(*outnet->pending);
	s += (sizeof(struct pending) + comm_timer_get_mem(NULL)) * 
		outnet->pending->count;
	s += sizeof(*outnet->serviced);
	s += outnet->svcd_overhead;
	RBTREE_FOR(sq, struct serviced_query*, outnet->serviced) {
		s += sizeof(*sq) + sq->qbuflen;
		for(sb = sq->cblist; sb; sb = sb->next)
			s += sizeof(*sb);
	}
	/* DNS-over-HTTPS queries, active and waiting: the response buffer,
	 * the request, the timers and the comm point with its buffer */
	s += comm_timer_get_mem(outnet->doh_start_timer);
	s += comm_timer_get_mem(outnet->doh_done_timer);
	if(outnet->doh_carrier)
		s += sizeof(*outnet->doh_carrier);
#ifdef USE_DOH_UPSTREAM_H2
	s += doh_h2_get_mem(outnet);
#endif
	for(doh = outnet->doh_all; doh; doh = doh->all_next) {
		s += sizeof(*doh);
		s += comm_timer_get_mem(doh->timer);
		s += comm_timer_get_mem(doh->connect_timer);
		s += comm_timer_get_mem(doh->fail_timer);
		if(doh->resp)
			s += sizeof(*doh->resp) +
				sldns_buffer_capacity(doh->resp);
		if(doh->req)
			s += sizeof(*doh->req) +
				sldns_buffer_capacity(doh->req);
		if(doh->cp) {
			/* comm_point_get_mem does not count the buffer of
			 * a comm_http point; it is sized like udp_buff */
			s += comm_point_get_mem(doh->cp);
			s += sizeof(*doh->cp->buffer) +
				sldns_buffer_capacity(doh->cp->buffer);
		}
	}
	return s;
}

size_t 
serviced_get_mem(struct serviced_query* sq)
{
	struct service_callback* sb;
	size_t s;
	s = sizeof(*sq) + sq->qbuflen;
	for(sb = sq->cblist; sb; sb = sb->next)
		s += sizeof(*sb);
	if(sq->status == serviced_query_UDP_EDNS ||
		sq->status == serviced_query_UDP ||
		sq->status == serviced_query_UDP_EDNS_FRAG ||
		sq->status == serviced_query_UDP_EDNS_fallback) {
		s += sizeof(struct pending);
		s += comm_timer_get_mem(NULL);
	} else if(sq->status == serviced_query_DOH) {
		/* the doh_query, its buffers and comm point are part of the
		 * main outside network mem, see outnet_get_mem */
	} else {
		/* does not have size of the pkt pointer */
		/* always has a timer except on malloc failures */

		/* these sizes are part of the main outside network mem */
		/*
		s += sizeof(struct waiting_tcp);
		s += comm_timer_get_mem(NULL);
		*/
	}
	return s;
}

#ifndef DISABLE_EXPLICIT_PORT_RANDOMISATION
/** Setup shared port interface */
static int shared_ports_setup_if(struct shared_ports_if* shpif, char* str,
	int* availports, int numavailports)
{
	shpif->avail_ports = (int*)memdup(availports,
		(size_t)numavailports*sizeof(int));
	if(!shpif->avail_ports)
		return 0;
	shpif->avail_total = numavailports;
	shpif->inuse = 0;
	shpif->pfxlen = 0;
	if(!ipstrtoaddr(str, UNBOUND_DNS_PORT, &shpif->addr, &shpif->addrlen) &&
	   !netblockstrtoaddr(str, UNBOUND_DNS_PORT, &shpif->addr,
	   &shpif->addrlen, &shpif->pfxlen))
		return 0;
	return 1;
}
#endif

#ifndef DISABLE_EXPLICIT_PORT_RANDOMISATION
/** Allocate shared ports interfaces */
static int shared_ports_alloc_ifs(struct shared_ports* shp, char** ifs,
	int num_ifs, int do_ip4, int do_ip6, int* availports,
	int numavailports)
{
#ifndef INET6
	do_ip6 = 0;
#endif
	calc_num46(ifs, num_ifs, do_ip4, do_ip6,
		&shp->num_ip4, &shp->num_ip6);
	if(shp->num_ip4 != 0) {
		if(!(shp->ip4_ifs = (struct shared_ports_if*)calloc(
			(size_t)shp->num_ip4,
			sizeof(struct shared_ports_if))))
			return 0;
	}
	if(shp->num_ip6 != 0) {
		if(!(shp->ip6_ifs = (struct shared_ports_if*)calloc(
			(size_t)shp->num_ip6,
			sizeof(struct shared_ports_if))))
			return 0;
	}
	if(num_ifs == 0) {
		if(do_ip4 && !shared_ports_setup_if(&shp->ip4_ifs[0],
			"0.0.0.0", availports, numavailports))
			return 0;
		if(do_ip6 && !shared_ports_setup_if(&shp->ip6_ifs[0],
			"::", availports, numavailports))
			return 0;
	} else {
		size_t done_4 = 0, done_6 = 0;
		int i;
		for(i=0; i<num_ifs; i++) {
			if(str_is_ip6(ifs[i]) && do_ip6 &&
				(int)done_6 < shp->num_ip6) {
				if(!shared_ports_setup_if(&shp->ip6_ifs[done_6],
					ifs[i], availports, numavailports))
					return 0;
				done_6++;
			}
			if(!str_is_ip6(ifs[i]) && do_ip4 &&
				(int)done_4 < shp->num_ip4) {
				if(!shared_ports_setup_if(&shp->ip4_ifs[done_4],
					ifs[i], availports, numavailports))
					return 0;
				done_4++;
			}
		}
	}
	return 1;
}
#endif

struct shared_ports* shared_ports_create(char** ifs, int num_ifs, int do_ip4,
	int do_ip6, int* availports, int numavailports)
{
	struct shared_ports* shp = calloc(1, sizeof(*shp));
	if(!shp) {
		log_err("malloc failed");
		return NULL;
	}
	lock_basic_init(&shp->lock);
	lock_protect(&shp->lock, &shp->ip4_ifs, sizeof(shp->ip4_ifs));
	lock_protect(&shp->lock, &shp->num_ip4, sizeof(shp->num_ip4));
	lock_protect(&shp->lock, &shp->ip6_ifs, sizeof(shp->ip6_ifs));
	lock_protect(&shp->lock, &shp->num_ip6, sizeof(shp->num_ip6));

#ifndef DISABLE_EXPLICIT_PORT_RANDOMISATION
	/* Allocate interfaces */
	lock_basic_lock(&shp->lock);
	if(!shared_ports_alloc_ifs(shp, ifs, num_ifs, do_ip4, do_ip6,
		availports, numavailports)) {
		log_err("malloc failed");
		shared_ports_delete(shp);
		return NULL;
	}
	lock_basic_unlock(&shp->lock);
#else
	(void)ifs; (void)num_ifs; (void)do_ip4; (void)do_ip6;
	(void)availports; (void)numavailports;
#endif
	return shp;
}

#ifndef DISABLE_EXPLICIT_PORT_RANDOMISATION
/** Delete shared ports interface structure */
static void shared_ports_if_delete(struct shared_ports_if* shpif)
{
	if(!shpif)
		return;
	free(shpif->avail_ports);
}
#endif

void shared_ports_delete(struct shared_ports* shp)
{
#ifndef DISABLE_EXPLICIT_PORT_RANDOMISATION
	int i;
#endif
	if(!shp)
		return;
	lock_basic_destroy(&shp->lock);
#ifndef DISABLE_EXPLICIT_PORT_RANDOMISATION
	for(i=0; i<shp->num_ip4; i++) {
		shared_ports_if_delete(&shp->ip4_ifs[i]);
	}
	free(shp->ip4_ifs);
	for(i=0; i<shp->num_ip6; i++) {
		shared_ports_if_delete(&shp->ip6_ifs[i]);
	}
	free(shp->ip6_ifs);
#endif
	free(shp);
}

struct shared_ports_if* shared_ports_find_if(struct shared_ports* shp,
	struct sockaddr_storage* addr, socklen_t addrlen, int pfxlen)
{
#ifndef DISABLE_EXPLICIT_PORT_RANDOMISATION
	struct shared_ports_if* ret, *ifs = NULL;
	int i, num_ifs = 0;
	lock_basic_lock(&shp->lock);
	if(addr_is_ip6(addr, addrlen)) {
		ifs = shp->ip6_ifs;
		num_ifs = shp->num_ip6;
	} else {
		ifs = shp->ip4_ifs;
		num_ifs = shp->num_ip4;
	}
	for(i=0; i<num_ifs; i++) {
		if(sockaddr_cmp(addr, addrlen, &ifs[i].addr,
			ifs[i].addrlen) == 0
			&& pfxlen == ifs[i].pfxlen) {
			ret = &ifs[i];
			lock_basic_unlock(&shp->lock);
			return ret;
		}
	}
	lock_basic_unlock(&shp->lock);
	return NULL;
#else
	(void)shp; (void)addr; (void)addrlen; (void)pfxlen;
	return NULL;
#endif
}

int shared_ports_fetch_random(struct shared_ports* shp,
	struct shared_ports_if* shpif, struct ub_randstate* rnd,
	int udp_connect, int reusenum, int* port, int* reused)
{
#ifndef DISABLE_EXPLICIT_PORT_RANDOMISATION
	int portno = 0, my_port = 0;
	if(!shpif)
		return 0;
#  ifdef THREADS_DISABLED
	(void)shp;
#  endif
	lock_basic_lock(&shp->lock);
	if(udp_connect) {
		/* if we connect() we cannot reuse fds for a port. */
		if(shpif->inuse >= shpif->avail_total) {
			lock_basic_unlock(&shp->lock);
			return 0;
		}
		my_port = ub_random_max(rnd,
			shpif->avail_total - shpif->inuse);
	} else {
		/* select from free ports and open ports on this thread. */
		if(shpif->inuse >= shpif->avail_total) {
			lock_basic_unlock(&shp->lock);
			if(reusenum == 0) {
				return 0;
			}
			my_port = ub_random_max(rnd, reusenum);
			*port = my_port;
			*reused = 1;
			return 1;
		}
		my_port = ub_random_max(rnd, shpif->avail_total - shpif->inuse
			+ reusenum);
		if(my_port < reusenum) {
			/* port already open */
			lock_basic_unlock(&shp->lock);
			*port = my_port;
			*reused = 1;
			return 1;
		}
		my_port -= reusenum;
	}
	log_assert(shpif->inuse < shpif->avail_total);
	log_assert(my_port >= 0 && my_port < shpif->avail_total);
	portno = shpif->avail_ports[my_port];
	shpif->avail_ports[my_port] =
		shpif->avail_ports[shpif->avail_total-shpif->inuse-1];
	shpif->inuse++;
	lock_basic_unlock(&shp->lock);
	*port = portno;
	*reused = 0;
	return 1;
#else
	(void)shp; (void)shpif; (void)rnd; (void)udp_connect;
	(void)reusenum;
	*port = 0;
	*reused = 0;
	return 1;
#endif
}

void shared_ports_return_port(struct shared_ports* shp,
	struct shared_ports_if* shpif, int port)
{
#ifndef DISABLE_EXPLICIT_PORT_RANDOMISATION
	if(!shpif)
		return;
#  ifdef THREADS_DISABLED
	(void)shp;
#  endif
	lock_basic_lock(&shp->lock);
	log_assert(shpif->inuse > 0);
	shpif->avail_ports[shpif->avail_total - shpif->inuse] = port;
	shpif->inuse--;
	lock_basic_unlock(&shp->lock);
#else
	(void)shp; (void)shpif; (void)port;
#endif
}
