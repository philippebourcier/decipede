// Non-blocking status web server on port 80 (core 0).
//   /             HTML status page (auto-refresh 45 s), same as base.py
//   /status.json  the same data as JSON
#pragma once

void http_server_poll(void);
// Put closed port-80 sockets back to listening. Core 0's poll does it, and
// core 1 between its NTRIP work: when core 0 is busy for a while (signature
// check, flash write), new connections then wait for it instead of being
// refused. Safe from either core.
void http_server_rearm(void);
