#ifndef BSESS_MCP_H
#define BSESS_MCP_H

#include "bsess.h"

/* Local stdio MCP server: line-delimited JSON-RPC 2.0 on stdin/stdout only.
 * No network listener, no implicit browser launch, no authenticated request.
 * stdout carries protocol messages exclusively; diagnostics go to stderr.
 * Tool results are CLI JSON envelopes re-read through this executable with
 * canonical argument dispatch; values are [redacted] unless the caller passes
 * an explicit reveal=true and the server was not started with --redact. */
int bs_mcp_run(const bs_options *options, bs_error *error);

#endif
