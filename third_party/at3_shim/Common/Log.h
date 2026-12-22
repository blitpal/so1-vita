/* Shim: route the decoder's log calls to stderr-free no-ops (errors are reported
   through decode return values). */
#pragma once
#define DEBUG_LOG(t, ...) ((void)0)
#define INFO_LOG(t, ...) ((void)0)
#define WARN_LOG(t, ...) ((void)0)
#define ERROR_LOG(t, ...) ((void)0)
