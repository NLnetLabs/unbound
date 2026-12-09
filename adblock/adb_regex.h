/*
 * adblock/adb_regex.h - regular expressions for adblock filter rules.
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
 * Regular expressions for the regex rules (/.../) of adblock filter
 * lists, with PCRE2 (configure --with-libpcre2). AdGuard evaluates these
 * rules with Go's regexp (RE2 syntax), so the PCRE2 constructs that RE2
 * does not have (lookaround, backreferences, atomic groups, possessive
 * repetition, recursion, conditionals, \K, verbs, {,n}) are refused, as
 * AdGuard would refuse the rule. Matching is bounded: a list is
 * downloaded and untrusted, and PCRE2 backtracks, so each match has a
 * match limit and a depth limit, and a match that hits one counts as no
 * match.
 * Without PCRE2 every regex fails to compile, with an error that says so.
 */

#ifndef ADBLOCK_ADB_REGEX_H
#define ADBLOCK_ADB_REGEX_H

/** most backtracking steps of one match (pcre2_set_match_limit), also
 * when rules are probed at load time */
#define ADB_REGEX_MATCH_LIMIT 10000

/** a compiled regular expression; opaque */
struct adb_regex;

/** per-thread scratch for matching; opaque */
struct adb_regex_scratch;

/**
 * Compile a regular expression.
 * @param pattern: the expression (not terminated).
 * @param len: its length.
 * @param icase: match letters case-insensitively.
 * @param err: on failure set to a static string saying why.
 * @return NULL on failure.
 */
struct adb_regex* adb_regex_compile(const char* pattern, size_t len,
	int icase, const char** err);

/**
 * Make scratch space for matching. One is needed per thread that
 * matches at the same time.
 * @return NULL on malloc failure.
 */
struct adb_regex_scratch* adb_regex_scratch_create(void);

/**
 * Free scratch space.
 * @param sc: scratch or NULL.
 */
void adb_regex_scratch_delete(struct adb_regex_scratch* sc);

/**
 * Lower the match limit of a scratch (for probing rules at load time).
 * @param sc: scratch.
 * @param limit: the PCRE2 match limit.
 */
void adb_regex_scratch_limit(struct adb_regex_scratch* sc, uint32_t limit);

/**
 * Search for a match anywhere in s (like Go's MatchString).
 * @param re: compiled expression.
 * @param sc: scratch space.
 * @param s: subject.
 * @param len: length of s.
 * @return 1 if it matches, 0 if not, -1 if a limit was hit (backtracking
 *	that went on too long; treat it as no match and log it).
 */
int adb_regex_match(const struct adb_regex* re,
	struct adb_regex_scratch* sc, const char* s, size_t len);

/**
 * Free a compiled expression.
 * @param re: expression, or NULL.
 */
void adb_regex_free(struct adb_regex* re);

/** @return 1 if regular expressions are available (built with PCRE2) */
int adb_regex_available(void);

#endif /* ADBLOCK_ADB_REGEX_H */
