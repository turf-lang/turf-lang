/*
 * runtime/turfrt_error.c -- the trace of an error on its way up, and the
 * report of one that ends the program (#406). See turfrt.h for the contracts.
 */

#include "turfrt.h"

#include <stdio.h>
#include <string.h>

/* The newest steps are kept and the older ones only counted. */
enum { MaxSteps = 32, FirstCapacity = 4 };

/* `steps` has room for FirstCapacity, and doubles when it is full, up to
 * MaxSteps; from there it is a ring. Its pointers are to constants, so the
 * block has no descriptor. */
typedef struct TurfErrorTrace {
  uint64_t count;
  const TurfErrorSite *steps[];
} TurfErrorTrace;

static size_t trace_size(uint64_t capacity) {
  return sizeof(TurfErrorTrace) + capacity * sizeof(const TurfErrorSite *);
}

TurfErrorValue *turf_rt_trace_error(const TurfErrorValue *err, const TurfErrorSite *site,
                                    const TurfTypeDesc *desc) {
  TurfErrorValue *traced;
  if (!err->trace) {
    TurfErrorTrace *fresh = turf_rt_alloc(trace_size(FirstCapacity), NULL);
    fresh->count = 0;
    traced = turf_rt_alloc(sizeof *traced, desc);
    *traced = *err;
    traced->trace = fresh;
  } else {
    traced = (TurfErrorValue *)err; /* already the copy made above */
  }

  TurfErrorTrace *trace = traced->trace;
  const uint64_t n = trace->count;
  if (n >= FirstCapacity && n < MaxSteps && (n & (n - 1)) == 0)
    traced->trace = trace = turf_rt_realloc(trace, trace_size(n * 2), NULL);
  trace->steps[n % MaxSteps] = site;
  trace->count = n + 1;
  return traced;
}

void turf_rt_forget_trace(TurfErrorValue *err) {
  if (err->trace) /* never set in a constant, which must not be written */
    err->trace = NULL;
}

static void print_trace(const TurfErrorTrace *trace) {
  const uint64_t dropped = trace->count > MaxSteps ? trace->count - MaxSteps : 0;
  if (dropped)
    fprintf(stderr, "  (%llu earlier step%s not shown)\n", (unsigned long long)dropped,
            dropped == 1 ? "" : "s");
  int width = 0;
  for (uint64_t i = dropped; i < trace->count; ++i) {
    const int length = (int)strlen(trace->steps[i % MaxSteps]->function);
    width = length > width ? length : width;
  }
  for (uint64_t i = dropped; i < trace->count; ++i) {
    const TurfErrorSite *site = trace->steps[i % MaxSteps];
    fprintf(stderr, "  returned from %-*s at %s:%lld\n", width, site->function, site->file,
            (long long)site->line);
  }
}

int turf_rt_report_error(const TurfErrorValue *err) {
  /* As in turf_rt_panic(): what the program printed comes first. */
  fflush(stdout);
  const char *text = err->message && err->message[0] ? err->message : err->tag;
  fprintf(stderr, "error: %s\n", text);
  if (err->trace)
    print_trace(err->trace);
  fflush(stderr);
  return 1;
}
