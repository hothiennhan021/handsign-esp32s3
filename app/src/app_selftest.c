#include "app_selftest.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"

static const char *TAG = "selftest";
static const char *const RESULT_STR[] = {"PASS", "WARN", "FAIL"};

#define MAX_RESULTS 12

static struct {
  const char *name;  // static string
  st_result_t r;
  char detail[96];
} s_res[MAX_RESULTS];
static int s_n;

void selftest_report(const char *name, st_result_t r, const char *fmt, ...) {
  int i = 0;
  while (i < s_n && strcmp(s_res[i].name, name) != 0) i++;
  if (i == s_n) {
    if (s_n >= MAX_RESULTS) return;
    s_n++;
  }
  s_res[i].name = name;
  s_res[i].r = r;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(s_res[i].detail, sizeof(s_res[i].detail), fmt, ap);
  va_end(ap);

  if (r == ST_FAIL) ESP_LOGE(TAG, "[FAIL] %s: %s", name, s_res[i].detail);
  else if (r == ST_WARN) ESP_LOGW(TAG, "[WARN] %s: %s", name, s_res[i].detail);
  else ESP_LOGI(TAG, "[PASS] %s: %s", name, s_res[i].detail);
}

int selftest_count(st_result_t r) {
  int n = 0;
  for (int i = 0; i < s_n; i++)
    if (s_res[i].r == r) n++;
  return n;
}

void selftest_print(void) {
  printf("\n======================= self-test =======================\n");
  for (int i = 0; i < s_n; i++) printf("%-4s  %-8s %s\n", RESULT_STR[s_res[i].r], s_res[i].name, s_res[i].detail);
  printf("---------------------------------------------------------\n");
  printf("%d pass, %d warn, %d fail\n", selftest_count(ST_PASS), selftest_count(ST_WARN), selftest_count(ST_FAIL));
  printf("=========================================================\n\n");
}
