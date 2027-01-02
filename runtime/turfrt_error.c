/*
 * runtime/turfrt_error.c -- the report of an error that ends the program
 * (#406). See turfrt.h for the contract.
 */

#include "turfrt.h"

#include <stdio.h>

int turf_rt_report_error(const TurfErrorValue *err) {
  /* As in turf_rt_panic(): what the program printed comes first. */
  fflush(stdout);
  const char *text = err->message && err->message[0] ? err->message : err->tag;
  fprintf(stderr, "error: %s\n", text);
  fflush(stderr);
  return 1;
}
