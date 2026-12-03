#pragma once
// The network fetch test (nettest.c; spikes/16-network-in-title): development
// builds only (PS5WK_DEBUG_BUILD). The title runs it for POST /debug/net-test
// (apps/title/ps5browser.c), ps5wk-child as the task payload "nettest", so
// the same libsoup requests can be timed in a payload (where the
// NetworkProcess runs now), on a thread of the title, and on the title's
// main loop (where a NetworkProcess in the title would run).
#ifdef PS5WK_DEBUG_BUILD
#ifdef __cplusplus
extern "C" {
#endif

typedef void (*PS5WKNetTestSay)(const char* line, void* data);
typedef void (*PS5WKNetTestEnded)(int failed, void* data);

// The keys of a test's description, NULL at the end: what the title passes
// on from a request (nothing else reaches a payload's launch header).
extern const char* const ps5wk_net_test_keys[];

// One test, described by "key=value&key=value" (values percent-encoded;
// nettest.c lists the keys), on the calling thread's main context (the
// thread-default one, else the default): it returns at once and the test's
// sources run as that context is iterated, beside whatever else it has.
// Every line goes to say, without a newline, on that thread. 0: started,
// and ended is called once from that context (failed: a request failed or
// the time ran out). -1: not started (say has why); ended is not called.
int ps5wk_net_test_start(const char* spec, const char* process, PS5WKNetTestSay say, void* data, PS5WKNetTestEnded ended, void* endedData);

// The same on the calling thread, with a main context of its own that
// nothing else uses, until the test ends. 0: every request succeeded.
int ps5wk_net_test(const char* spec, const char* process, PS5WKNetTestSay say, void* data);

#ifdef __cplusplus
}
#endif
#endif
