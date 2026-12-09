/*
 * adblock/adb_regex.c - regular expressions for adblock filter rules.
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
 * PCRE2 wrapper for the regex rules of adblock filter lists.
 */
#include "config.h"
#include "adblock/adb_regex.h"
#include <ctype.h>
#include <string.h>
#ifdef HAVE_PCRE2
#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>
#endif

/** deepest backtracking of one match (pcre2_set_depth_limit) */
#define ADB_REGEX_DEPTH_LIMIT 1000
/** most heap for one match, KiB (pcre2_set_heap_limit) */
#define ADB_REGEX_HEAP_LIMIT 1024
/** longest pattern taken */
#define ADB_REGEX_MAX_PATTERN 1024

/** skip a \\Q...\\E quote at p[i] ('\\' 'Q'); @return index after it */
static size_t
skip_quote(const char* p, size_t len, size_t i)
{
	for(i += 2; i + 1 < len; i++)
		if(p[i] == '\\' && p[i+1] == 'E')
			return i + 2;
	return len;
}

/** skip a [:name:] at p[i] inside a class, @return index after it, or i */
static size_t
skip_posix(const char* p, size_t len, size_t i)
{
	size_t j;
	if(i + 1 >= len || p[i] != '[' || p[i+1] != ':')
		return i;
	for(j = i + 2; j + 1 < len; j++)
		if(p[j] == ':' && p[j+1] == ']')
			return j + 2;
	return i;
}

/**
 * Refuse the constructs PCRE2 has and RE2 (Go regexp, which AdGuard uses)
 * does not, so that a rule AdGuard drops is dropped here too.
 * @return NULL if the pattern is fine, else why not.
 */
static const char*
re2_only(const char* p, size_t len)
{
	size_t i = 0;
	int inclass = 0;
	while(i < len) {
		char c = p[i];
		if(c == '\\') {
			char e;
			if(i + 1 >= len)
				return "trailing backslash";
			e = p[i+1];
			if(e == 'Q') {
				if(inclass)
					return "escape not in RE2";
				i = skip_quote(p, len, i);
				continue;
			}
			if(!inclass && e >= '1' && e <= '9')
				return "backreferences not supported";
			if(e == 'g' || e == 'k' || e == 'K' || e == 'R' ||
				e == 'X' || e == 'G' || e == 'Z' || e == 'h' ||
				e == 'H' || e == 'V' || e == 'N' || e == 'o' ||
				e == 'c' || e == 'e' || e == 'u' || e == 'U' ||
				e == 'l' || e == 'L')
				return "escape not in RE2";
			i += 2;
			continue;
		}
		if(inclass) {
			size_t j = skip_posix(p, len, i);
			if(j != i) {
				i = j;
				continue;
			}
			if(c == ']')
				inclass = 0;
			i++;
			continue;
		}
		if(c == '[') {
			inclass = 1;
			i++;
			/* a ']' right after '[' or '[^' is a literal */
			if(i < len && p[i] == '^')
				i++;
			if(i < len && p[i] == ']')
				i++;
			continue;
		}
		if(c == '(' && i + 1 < len && p[i+1] == '*')
			return "verbs not supported";
		if(c == '(' && i + 1 < len && p[i+1] == '?') {
			/* RE2 has only (?flags) (?flags:re) (?P<name>re)
			 * (?<name>re), flags [imsU]*(-[imsU]+)? */
			size_t j = i + 2;
			if(j < len && (p[j] == '<' || (p[j] == 'P' &&
				j + 1 < len && p[j+1] == '<'))) {
				size_t n;
				j += (p[j] == 'P') ? 2 : 1;
				n = j;
				while(j < len && (isalnum((unsigned char)p[j]) ||
					p[j] == '_'))
					j++;
				if(j == n || j >= len || p[j] != '>')
					return "group syntax not in RE2";
			} else {
				int neg = 0, saw = 0;
				for(; j < len; j++) {
					if(p[j] == 'i' || p[j] == 'm' ||
						p[j] == 's' || p[j] == 'U')
						saw = 1;
					else if(p[j] == '-' && !neg) {
						neg = 1;
						saw = 0;
					} else	break;
				}
				if(j >= len || (p[j] != ':' && p[j] != ')') ||
					(neg && !saw))
					return "group syntax not in RE2";
			}
		}
		if((c == '*' || c == '+' || c == '?' || c == '}') &&
			i + 1 < len && p[i+1] == '+')
			return "possessive repetition not supported";
		if(c == '{' && i + 1 < len && p[i+1] == ',')
			return "{,n} is not a repetition in RE2";
		i++;
	}
	return NULL;
}

#ifdef HAVE_PCRE2

/**
 * Rewrite an RE2 pattern (that passed re2_only) into the same regex in
 * PCRE2 syntax: a named group becomes (?: (names are unused, and PCRE2
 * refuses a leading digit or a repeated name), and a quantified
 * empty-width assertion (\\b* ^? \\A{2}), which RE2 takes and PCRE2
 * refuses, is wrapped in (?:...).
 * @return the new pattern (malloced, *olen set) or NULL on malloc failure.
 */
static char*
re2_to_pcre2(const char* p, size_t len, size_t* olen)
{
	char* o = malloc(len * 5 + 1);
	size_t i = 0, k = 0;
	int inclass = 0;
	if(!o)
		return NULL;
	while(i < len) {
		char c = p[i];
		size_t w = 0; /* width of an assertion at i, 0 if none */
		if(c == '\\' && i + 1 < len) {
			char e = p[i+1];
			if(!inclass && e == 'Q') {
				size_t j = skip_quote(p, len, i);
				memcpy(o+k, p+i, j-i);
				k += j-i;
				i = j;
				continue;
			}
			if(!inclass && (e == 'b' || e == 'B' || e == 'A' ||
				e == 'z'))
				w = 2;
			else {
				o[k++] = c;
				o[k++] = e;
				i += 2;
				continue;
			}
		} else if(inclass) {
			size_t j = skip_posix(p, len, i);
			if(j != i) {
				memcpy(o+k, p+i, j-i);
				k += j-i;
				i = j;
				continue;
			}
			if(c == ']')
				inclass = 0;
			o[k++] = c;
			i++;
			continue;
		} else if(c == '[') {
			o[k++] = c;
			i++;
			inclass = 1;
			if(i < len && p[i] == '^')
				o[k++] = p[i++];
			if(i < len && p[i] == ']')
				o[k++] = p[i++];
			continue;
		} else if(c == '^' || c == '$') {
			w = 1;
		} else if(c == '(' && i + 2 < len && p[i+1] == '?' &&
			(p[i+2] == '<' || p[i+2] == 'P')) {
			/* named group, checked by re2_only */
			while(i < len && p[i] != '>')
				i++;
			i++;
			memcpy(o+k, "(?:", 3);
			k += 3;
			continue;
		}
		if(w) {
			int q = (i + w < len && (p[i+w] == '*' || p[i+w] == '+' ||
				p[i+w] == '?' || p[i+w] == '{'));
			if(q) { memcpy(o+k, "(?:", 3); k += 3; }
			memcpy(o+k, p+i, w);
			k += w;
			if(q) o[k++] = ')';
			i += w;
			continue;
		}
		o[k++] = c;
		i++;
	}
	o[k] = 0;
	*olen = k;
	return o;
}

/** compiled expression */
struct adb_regex {
	/** the code */
	pcre2_code* code;
	/** JIT compiled */
	int jit;
};

/** scratch */
struct adb_regex_scratch {
	/** match data, one pair */
	pcre2_match_data* md;
	/** match context with the limits */
	pcre2_match_context* mc;
};

int
adb_regex_available(void)
{
	return 1;
}

struct adb_regex*
adb_regex_compile(const char* pattern, size_t len, int icase,
	const char** err)
{
	struct adb_regex* re;
	int errcode = 0;
	PCRE2_SIZE erroff = 0;
	/* PCRE2_NO_START_OPTIMIZE: the start-of-match optimisation of PCRE2
	 * 10.49 misses matches after a (...){0} group (found by fuzzing
	 * against Go regexp); hostnames are short, it costs little */
	uint32_t opts = PCRE2_DOLLAR_ENDONLY | PCRE2_NEVER_BACKSLASH_C |
		PCRE2_NO_AUTO_CAPTURE | PCRE2_NEVER_UTF | PCRE2_NEVER_UCP |
		PCRE2_NO_START_OPTIMIZE;
	if(len > ADB_REGEX_MAX_PATTERN) {
		*err = "pattern too long";
		return NULL;
	}
	if((*err = re2_only(pattern, len)) != NULL)
		return NULL;
	if(icase)
		opts |= PCRE2_CASELESS;
	re = calloc(1, sizeof(*re));
	if(!re) {
		*err = "out of memory";
		return NULL;
	}
	{
		size_t plen = 0;
		char* pp = re2_to_pcre2(pattern, len, &plen);
		if(!pp) {
			*err = "out of memory";
			free(re);
			return NULL;
		}
		re->code = pcre2_compile((PCRE2_SPTR)pp, plen, opts, &errcode,
			&erroff, NULL);
		free(pp);
	}
	if(!re->code) {
		*err = "syntax error";
		free(re);
		return NULL;
	}
	re->jit = (pcre2_jit_compile(re->code, PCRE2_JIT_COMPLETE) == 0);
	return re;
}

struct adb_regex_scratch*
adb_regex_scratch_create(void)
{
	struct adb_regex_scratch* sc = calloc(1, sizeof(*sc));
	if(!sc)
		return NULL;
	sc->md = pcre2_match_data_create(1, NULL);
	sc->mc = pcre2_match_context_create(NULL);
	if(!sc->md || !sc->mc) {
		adb_regex_scratch_delete(sc);
		return NULL;
	}
	pcre2_set_match_limit(sc->mc, ADB_REGEX_MATCH_LIMIT);
	pcre2_set_depth_limit(sc->mc, ADB_REGEX_DEPTH_LIMIT);
	pcre2_set_heap_limit(sc->mc, ADB_REGEX_HEAP_LIMIT);
	return sc;
}

void
adb_regex_scratch_limit(struct adb_regex_scratch* sc, uint32_t limit)
{
	if(sc && sc->mc)
		pcre2_set_match_limit(sc->mc, limit);
}

void
adb_regex_scratch_delete(struct adb_regex_scratch* sc)
{
	if(!sc)
		return;
	if(sc->md)
		pcre2_match_data_free(sc->md);
	if(sc->mc)
		pcre2_match_context_free(sc->mc);
	free(sc);
}

int
adb_regex_match(const struct adb_regex* re, struct adb_regex_scratch* sc,
	const char* s, size_t len)
{
	int r;
	if(re->jit)
		r = pcre2_jit_match(re->code, (PCRE2_SPTR)s, len, 0, 0,
			sc->md, sc->mc);
	else	r = pcre2_match(re->code, (PCRE2_SPTR)s, len, 0, 0,
			sc->md, sc->mc);
	if(r >= 0)
		return 1;
	if(r == PCRE2_ERROR_NOMATCH)
		return 0;
	/* a limit (match, depth, heap) or another error: no answer */
	return -1;
}

void
adb_regex_free(struct adb_regex* re)
{
	if(!re)
		return;
	pcre2_code_free(re->code);
	free(re);
}

#else /* !HAVE_PCRE2 */

int
adb_regex_available(void)
{
	return 0;
}

struct adb_regex*
adb_regex_compile(const char* pattern, size_t len, int icase,
	const char** err)
{
	(void)pattern;
	(void)len;
	(void)icase;
	(void)re2_only;
	*err = "built without PCRE2 (configure --with-libpcre2)";
	return NULL;
}

struct adb_regex_scratch*
adb_regex_scratch_create(void)
{
	/* not NULL, so that callers need no special case */
	return (struct adb_regex_scratch*)calloc(1, 1);
}

void
adb_regex_scratch_delete(struct adb_regex_scratch* sc)
{
	free(sc);
}

void
adb_regex_scratch_limit(struct adb_regex_scratch* sc, uint32_t limit)
{
	(void)sc;
	(void)limit;
}

int
adb_regex_match(const struct adb_regex* re, struct adb_regex_scratch* sc,
	const char* s, size_t len)
{
	(void)re;
	(void)sc;
	(void)s;
	(void)len;
	return 0;
}

void
adb_regex_free(struct adb_regex* re)
{
	(void)re;
}

#endif /* HAVE_PCRE2 */
