BaseName: doh_upstream_h2
Version: 1.0
Description: DNS-over-HTTPS upstream over HTTP/2 against a Python h2 test server: multiplexing, MAX_CONCURRENT_STREAMS 1, GOAWAY, RST_STREAM, stream deadlines, a slow answer on a quiet connection (PING keeps it), silent server (unanswered PING closes it), connection reset, ALPN http/1.1 fallback, bad responses, idle timeout, a frame flood that must not stall the worker, reload and stop with streams open. Needs python3 with the 'h2' package (pip install h2); skipped without it, or without nghttp2 in the build.
CreationDate: Thu Dec 03 20:00:00 CET 2026
Maintainer:
Category: 
Component:
CmdDepends: 
Depends: 
Help:
Pre: doh_upstream_h2.pre
Post: doh_upstream_h2.post
Test: doh_upstream_h2.test
AuxFiles:
Passed:
Failure:
