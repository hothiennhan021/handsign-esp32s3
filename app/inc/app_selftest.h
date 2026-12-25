/* Startup self-test results: each module reports one line, the summary is printed when the
 * checks are done and can be printed again with the `selftest` console command.
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  ST_PASS = 0,
  ST_WARN,   // works with reduced function (e.g. no SD card: beeps instead of speech)
  ST_FAIL,   // the module does not work
} st_result_t;

// Records (or replaces, if the name was reported before) one result and logs it.
void selftest_report(const char *name, st_result_t r, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
void selftest_print(void);
int selftest_count(st_result_t r);

#ifdef __cplusplus
}
#endif
