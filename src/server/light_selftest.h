#ifndef SERVER_LIGHT_SELFTEST_H
#define SERVER_LIGHT_SELFTEST_H

#include "server/server.h"

#include <stdbool.h>

// Sky light engine self-test (ItaocaServer --test-light): hand-built scenes
// checked cell by cell against an independent reference solver (open sky,
// roofs and overhangs across chunk borders, a tree canopy, deep water),
// incremental edits and evictions against fresh relights, snapshot capture
// against live reads, a client world rebuilt from chunk packets, and the
// server's own generated terrain relit in two orders. Logs "LIGHT_TEST: ok"
// lines and returns false on the first failure.
bool RunLightSelfTest(ServerState *Server);

#endif
