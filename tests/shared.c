#define FETCH_CODENAME "test"
#define FETCH_ARCH "test"
#define FETCH_OS "test"
#define main fetch_program_main
#define gethostname test_gethostname
#include "../fetch.c"
#undef main
#undef gethostname

int test_gethostname(char *name, size_t len) {
  memset(name, 'h', len);
  errno = ENAMETOOLONG;
  return -1;
}

static int failures;
#define CHECK(test) do { \
  if (!(test)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #test); failures++; } \
} while (0)

static void test_info_bounds(void) {
  fetch_line_count = 0;
  for (int i = 0; i < F_COUNT; i++) field_line[i] = -1;
  current_field = -1;
  add_line("title");
  add_line("-----");

  char long_value[MAX_LINE_LEN];
  memset(long_value, 'x', sizeof(long_value) - 1);
  long_value[sizeof(long_value) - 1] = '\0';
  for (int i = 0; i < MAX_FETCH_LINES - 2; i++) {
    current_field = i == 0 ? F_UPTIME : F_MEMORY;
    add_info("Long field", "%s", long_value);
  }
  current_field = F_GPU;
  add_info("Dropped", "value");
  CHECK(fetch_line_count == MAX_FETCH_LINES);
  CHECK(field_line[F_GPU] == -1);

  box_wrap_lines();
  CHECK(fetch_line_count == MAX_FETCH_LINES);
  CHECK(field_line[F_UPTIME] == 3);
  CHECK(field_line[F_MEMORY] == -1);
  CHECK(box_width > 0 && box_width <= (MAX_LINE_LEN - 16) / 3);
  CHECK(strstr(fetch_lines[2], "\xe2\x95\xad") == fetch_lines[2]);
  CHECK(strstr(fetch_lines[MAX_FETCH_LINES - 1], "\xe2\x95\xb0") ==
        fetch_lines[MAX_FETCH_LINES - 1]);
  for (int i = 2; i < fetch_line_count; i++) {
    CHECK(memchr(fetch_lines[i], '\0', MAX_LINE_LEN) != NULL);
    CHECK(visible_width(fetch_lines[i]) == box_width + 4);
  }

  is_refresh_pass = 1;
  current_field = F_UPTIME;
  add_info("Uptime", "refreshed");
  CHECK(fetch_line_count == MAX_FETCH_LINES);
  CHECK(strstr(fetch_lines[field_line[F_UPTIME]], "refreshed") != NULL);
  CHECK(visible_width(fetch_lines[field_line[F_UPTIME]]) == box_width + 4);
  is_refresh_pass = 0;
  box_width = 0;
}

static void test_box_without_title(void) {
  config_show_title = 0;
  fetch_line_count = 0;
  for (int i = 0; i < F_COUNT; i++) field_line[i] = -1;
  current_field = F_UPTIME;
  add_info("Uptime", "initial");
  current_field = F_MEMORY;
  add_info("Memory", "initial");
  current_field = -1;

  box_wrap_lines();
  CHECK(fetch_line_count == 4);
  CHECK(strstr(fetch_lines[0], "╭") == fetch_lines[0]);
  CHECK(strstr(fetch_lines[3], "╰") == fetch_lines[3]);
  CHECK(field_line[F_UPTIME] == 1);
  CHECK(field_line[F_MEMORY] == 2);
  CHECK(strstr(fetch_lines[1], "Uptime") != NULL);
  CHECK(strstr(fetch_lines[2], "Memory") != NULL);

  is_refresh_pass = 1;
  current_field = F_UPTIME;
  add_info("Uptime", "updated");
  CHECK(strstr(fetch_lines[1], "updated") != NULL);
  CHECK(visible_width(fetch_lines[1]) == box_width + 4);
  is_refresh_pass = 0;
  current_field = -1;
  box_width = 0;
  config_show_title = 1;
}

static void test_minimal_logos(void) {
  for (int shape = 0; shape < 3; shape++) {
    logo_rows = shape == 2 ? 3 : 1;
    for (int r = 0; r < logo_rows; r++)
      strcpy(logo_data[r], shape == 1 ? "@@@" : "@");
    process_logo();
    POINT_COUNT = 0;
    config_depth = 1.0f;
    depth_user_set = 1;
    build_points();
    CHECK(POINT_COUNT > 0);
    for (int i = 0; i < POINT_COUNT; i++)
      CHECK(isfinite(PX[i]) && isfinite(PY[i]) && isfinite(PZ[i]) &&
            isfinite(NX[i]) && isfinite(NY[i]) && isfinite(NZ[i]));
  }
}

static void test_truncated_utf8(void) {
  const char truncated[] = {'A', (char)0xf0, '\0'};
  char out[32];
  char *end = emit_clipped(out, out + sizeof(out), truncated, -1);
  *end = '\0';
  CHECK(strcmp(out, truncated) == 0);
}

static void test_hostname_termination(void) {
  fetch_line_count = 0;
  gather_title();
  char expected[68];
  memset(expected, 'h', 63);
  strcpy(expected + 63, "\033[0m");
  CHECK(fetch_line_count == 2);
  CHECK(strstr(fetch_lines[0], expected) != NULL);
}

static void test_terminal_text(void) {
  fetch_line_count = 0;
  add_line("é█\033[31mred\033[0m\033]52;c;YXVkaXQ=\007\r\235");
  CHECK(strstr(fetch_lines[0], "é█\033[31mred\033[0m") != NULL);
  CHECK(strstr(fetch_lines[0], "\033]") == NULL);
  CHECK(strchr(fetch_lines[0], '\007') == NULL);
  CHECK(strchr(fetch_lines[0], '\r') == NULL);
  CHECK(strchr(fetch_lines[0], (char)0x9d) == NULL);

  current_field = F_UPTIME;
  field_line[F_UPTIME] = 0;
  is_refresh_pass = 1;
  add_info("Test\033]52;c;YXVkaXQ=\007", "%s", "\033Ppayload\033\\");
  CHECK(strstr(fetch_lines[0], "\033]") == NULL);
  CHECK(strstr(fetch_lines[0], "\033P") == NULL);
  is_refresh_pass = 0;
  current_field = -1;

  parse_shading("\033\007\235\xc0\x9b" "é█");
  CHECK(shading_count == 2);
  CHECK(strcmp(shading_chars[0], "é") == 0);
  CHECK(strcmp(shading_chars[1], "█") == 0);
}

#ifndef __APPLE__
static int gpu_tag_is(const char *driver, const char *slot, const char *name,
                      int amd_apu, const char *want) {
  return strcmp(classify_gpu(driver, slot, name, amd_apu), want) == 0;
}

static void test_gpu_classification(void) {
  // Intel: an integrated GPU sits on the root bus, whatever its device
  // number, a card behind a PCIe bridge is discrete.
  CHECK(gpu_tag_is("i915", "0000:00:02.0", "Intel UHD Graphics", -1, "Integrated"));
  CHECK(gpu_tag_is("xe", "0000:00:02.0", "Intel Iris Xe Graphics", -1, "Integrated"));
  CHECK(gpu_tag_is("i915", "0000:00:03.0", "Intel Graphics", -1, "Integrated"));
  CHECK(gpu_tag_is("xe", "0000:00:02.0", "Intel Arc Graphics", -1, "Integrated"));
  CHECK(gpu_tag_is("i915", "0000:03:00.0", "DG2 [Arc A380]", -1, "Discrete"));
  CHECK(gpu_tag_is("xe", "0000:e1:00.0", "Battlemage [Arc B580]", -1, "Discrete"));
  CHECK(gpu_tag_is("i915", "", "Intel Graphics", -1, ""));
  CHECK(gpu_tag_is("xe", "bogus", "Intel Graphics", -1, ""));
  CHECK(pci_slot_bus("0000:03:00.0") == 3);
  CHECK(pci_slot_bus("0000:00:02.0") == 0);
  CHECK(pci_slot_bus("bogus") == -1);
  CHECK(pci_slot_bus("") == -1);

  CHECK(gpu_tag_is("nvidia", "", "AD106M [GeForce RTX 4070]", -1, "Discrete"));
  CHECK(gpu_tag_is("nouveau", "", "NVIDIA GPU", -1, "Discrete"));
  CHECK(gpu_tag_is("radeon", "", "AMD Graphics", -1, ""));
  CHECK(gpu_tag_is("", "", "Some GPU", -1, ""));

  // AMD: when the driver answers, that takes priority over what the name suggests
  CHECK(gpu_tag_is("amdgpu", "", "Navi 31 [Radeon RX 7900 XTX]", 1, "Integrated"));
  CHECK(gpu_tag_is("amdgpu", "", "Phoenix1", 0, "Discrete"));

  // AMD: the driver couldn't be asked (-1), so the name decides
  CHECK(gpu_tag_is("amdgpu", "", "Navi 31 [Radeon RX 7900 XTX]", -1, "Discrete"));
  CHECK(gpu_tag_is("amdgpu", "", "Navi 33 [Radeon RX 7600M]", -1, "Discrete"));
  CHECK(gpu_tag_is("amdgpu", "", "Vega 20 [Radeon Pro VII]", -1, "Discrete"));
  CHECK(gpu_tag_is("amdgpu", "", "Radeon PRO W7900 Graphics", -1, "Discrete"));
  CHECK(gpu_tag_is("amdgpu", "", "Aldebaran/MI200 [Instinct MI210]", -1, "Discrete"));
  CHECK(gpu_tag_is("amdgpu", "", "Phoenix1", -1, "Integrated"));
  CHECK(gpu_tag_is("amdgpu", "", "Rembrandt [Radeon 680M]", -1, "Integrated"));
  CHECK(gpu_tag_is("amdgpu", "", "Radeon 780M", -1, "Integrated"));
  CHECK(gpu_tag_is("amdgpu", "", "AMD Radeon Graphics", -1, "Integrated"));

  CHECK(gpu_tag_is("amdgpu", "", "AMD Graphics", -1, ""));
  CHECK(gpu_tag_is("amdgpu", "", "Some Graphics Card", -1, ""));
  CHECK(gpu_tag_is("amdgpu", "", "", -1, ""));

  // The driver query really failing: no such card, so no render node to open
  int apu = amdgpu_is_apu("card-does-not-exist", 0);
  CHECK(apu == -1);
  CHECK(gpu_tag_is("amdgpu", "", "Navi 31 [Radeon RX 7900 XTX]", apu, "Discrete"));
  CHECK(gpu_tag_is("amdgpu", "", "Phoenix1", apu, "Integrated"));
  CHECK(gpu_tag_is("amdgpu", "", "AMD Graphics", apu, ""));
}
#endif

static int ring_point_count(int solid) {
  logo_rows = 3;
  strcpy(logo_data[0], "MMM");
  strcpy(logo_data[1], "M M");
  strcpy(logo_data[2], "MMM");
  process_logo();
  POINT_COUNT = 0;
  config_depth = 1.0f;
  depth_user_set = 1;
  config_solid_edges = solid;
  build_points();
  config_solid_edges = 0;
  return POINT_COUNT;
}

static void test_solid_edges(void) {
  CHECK(ring_point_count(1) > ring_point_count(0));
}

int main(void) {
  test_info_bounds();
  test_box_without_title();
  test_minimal_logos();
  test_truncated_utf8();
  test_hostname_termination();
  test_terminal_text();
#ifndef __APPLE__
  test_gpu_classification();
#endif
  test_solid_edges();
  printf("Shared unit tests: %s\n", failures ? "FAILED" : "passed");
  return failures ? 1 : 0;
}
