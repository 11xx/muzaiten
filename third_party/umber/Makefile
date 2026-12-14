# umber static libraries, pkg-config metadata, install, and verification targets.
# Shaders are precompiled (shaders/generate.sh); Vulkan is loaded at run time (libvulkan.so.1).
CC ?= cc
CFLAGS ?= -O2 -g
OUT ?= build
PREFIX ?= /usr/local
LIBDIR ?= $(PREFIX)/lib
INCLUDEDIR ?= $(PREFIX)/include
PKGCONFIGDIR ?= $(LIBDIR)/pkgconfig

VERSION := $(shell cat VERSION)
PKGS = freetype2 harfbuzz
IS_CLANG := $(findstring clang,$(shell $(CC) --version 2>/dev/null | head -n 1))
STRICT = -std=c11 -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wvla \
         -Wno-unused-parameter -Wno-missing-field-initializers -Werror
ifneq ($(IS_CLANG),)
STRICT += -Wcomma -Wenum-float-conversion
endif

PURE_CFLAGS := $(CFLAGS) $(STRICT) -Iinclude -Isrc
override CFLAGS += $(STRICT) -Iinclude -Isrc $(shell pkg-config --cflags vulkan $(PKGS))

SOURCES = src/umber_base.c src/umber_uax29.c src/lens_plan.c src/core.c src/text.c src/vulkan.c
OBJECTS = $(SOURCES:src/%.c=$(OUT)/%.o)
INSPECTOR_OBJ = $(OUT)/inspector.o
AUTOPSY_OBJ = $(OUT)/autopsy.o
MATERIAL_REF_OBJ = $(OUT)/material_ref.o
GATE_OBJ = $(OUT)/gate.o
CPU_SOURCES = extensions/cpu/cpu.c extensions/cpu/cpu_text.c
CPU_OBJS = $(CPU_SOURCES:extensions/cpu/%.c=$(OUT)/%.o)
CPU_HEADERS = extensions/cpu/cpu.h extensions/cpu/cpu_internal.h
STUDIO_SOURCES = extensions/studio/studio_core.c extensions/studio/studio_panel.c \
                 extensions/studio/studio_input.c extensions/studio/studio_pins.c \
                 extensions/studio/studio_isolate.c extensions/studio/studio_thumb.c \
                 extensions/studio/studio_questions.c
STUDIO_OBJS = $(STUDIO_SOURCES:extensions/studio/%.c=$(OUT)/%.o)
STUDIO_HEADERS = extensions/studio/studio.h extensions/studio/studio_pins.h \
                 extensions/studio/studio_isolate.h extensions/studio/studio_thumb.h \
                 extensions/studio/studio_questions.h extensions/studio/studio_internal.h
AUTOPSY_CLI_OBJ = $(OUT)/umber-autopsy.o
HEADERS = src/umber_base.h src/lens_plan.h src/backend.h src/text.h src/shaders.h include/umber.h include/umber_vulkan.h

SANITIZERS = -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
LDLIBS = $(shell pkg-config --libs $(PKGS)) -lm -pthread -ldl
EXT_CFLAGS = $(filter-out -Isrc,$(CFLAGS))

all: $(OUT)/libumber.a $(OUT)/libumber_inspector.a $(OUT)/libumber_autopsy.a $(OUT)/libumber_material_ref.a $(OUT)/libumber_gate.a $(OUT)/libumber_cpu.a $(OUT)/libumber_studio.a $(OUT)/umber-autopsy $(OUT)/umber.pc

$(OUT)/libumber.a: $(OBJECTS)
	ar rcs $@ $^

$(OUT)/libumber_inspector.a: $(INSPECTOR_OBJ)
	ar rcs $@ $^

$(OUT)/libumber_autopsy.a: $(AUTOPSY_OBJ)
	ar rcs $@ $^

$(OUT)/libumber_material_ref.a: $(MATERIAL_REF_OBJ)
	ar rcs $@ $^

$(OUT)/libumber_gate.a: $(GATE_OBJ)
	ar rcs $@ $^

$(OUT)/libumber_cpu.a: $(CPU_OBJS)
	ar rcs $@ $^

$(OUT)/libumber_studio.a: $(STUDIO_OBJS)
	ar rcs $@ $^

$(OUT)/lens_plan.o: src/lens_plan.c src/lens_plan.h include/umber.h
	@mkdir -p $(OUT)
	$(CC) $(PURE_CFLAGS) -c $< -o $@

$(OUT)/%.o: src/%.c $(HEADERS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/inspector.o: extensions/inspector/inspector.c extensions/inspector/inspector.h include/umber.h
	@mkdir -p $(OUT)
	$(CC) $(EXT_CFLAGS) -Iextensions/inspector -c $< -o $@

$(OUT)/autopsy.o: extensions/autopsy/autopsy.c extensions/autopsy/autopsy.h include/umber.h
	@mkdir -p $(OUT)
	$(CC) $(EXT_CFLAGS) -Iextensions/autopsy -c $< -o $@

$(OUT)/material_ref.o: extensions/material_ref/material_ref.c extensions/material_ref/material_ref.h include/umber.h
	@mkdir -p $(OUT)
	$(CC) $(EXT_CFLAGS) -Iextensions/material_ref -c $< -o $@

$(OUT)/gate.o: extensions/gate/gate.c extensions/gate/gate.h extensions/material_ref/material_ref.h include/umber.h
	@mkdir -p $(OUT)
	$(CC) $(EXT_CFLAGS) -Iextensions/gate -Iextensions/material_ref -c $< -o $@

$(OUT)/cpu.o: extensions/cpu/cpu.c $(CPU_HEADERS) include/umber.h
	@mkdir -p $(OUT)
	$(CC) $(EXT_CFLAGS) -Iextensions/cpu -c $< -o $@

$(OUT)/cpu_text.o: extensions/cpu/cpu_text.c $(CPU_HEADERS) include/umber.h
	@mkdir -p $(OUT)
	$(CC) $(EXT_CFLAGS) -Iextensions/cpu -c $< -o $@

$(OUT)/studio_%.o: extensions/studio/studio_%.c $(STUDIO_HEADERS) include/umber.h extensions/inspector/inspector.h extensions/autopsy/autopsy.h
	@mkdir -p $(OUT)
	$(CC) $(EXT_CFLAGS) -Iextensions/inspector -Iextensions/autopsy -Iextensions/studio -c $< -o $@

$(OUT)/umber-autopsy.o: tools/umber-autopsy.c extensions/autopsy/autopsy.h include/umber.h include/umber_vulkan.h
	@mkdir -p $(OUT)
	$(CC) $(EXT_CFLAGS) -Iextensions/autopsy -c $< -o $@

$(OUT)/umber-autopsy: $(AUTOPSY_CLI_OBJ) $(OUT)/libumber_autopsy.a $(OUT)/libumber.a
	$(CC) $(CFLAGS) $^ $(LDLIBS) -o $@

# Install variables may change between the build and the install invocation.
PC_LIBDIR = $(patsubst $(PREFIX)/%,$${prefix}/%,$(LIBDIR))
PC_INCLUDEDIR = $(patsubst $(PREFIX)/%,$${prefix}/%,$(INCLUDEDIR))
$(OUT)/umber.pc: umber.pc.in VERSION FORCE
	@mkdir -p $(OUT)
	sed -e 's|@PREFIX@|$(PREFIX)|g' -e 's|@LIBDIR@|$(PC_LIBDIR)|g' \
	    -e 's|@INCLUDEDIR@|$(PC_INCLUDEDIR)|g' -e 's|@VERSION@|$(VERSION)|g' "$<" > "$@"

libs:
	@echo $(shell pkg-config --libs $(PKGS)) -lm -pthread -ldl

sanitized:
	@$(MAKE) --no-print-directory OUT=$(OUT)/sanitized CFLAGS='-O0 -g $(SANITIZERS)' \
		$(OUT)/sanitized/libumber.a $(OUT)/sanitized/libumber_inspector.a $(OUT)/sanitized/libumber_autopsy.a \
		$(OUT)/sanitized/libumber_material_ref.a $(OUT)/sanitized/libumber_gate.a $(OUT)/sanitized/libumber_cpu.a \
		$(OUT)/sanitized/libumber_studio.a

sanitized-libs:
	@echo $(SANITIZERS) $(shell pkg-config --libs $(PKGS)) -lm -pthread -ldl

install: all
	install -d $(DESTDIR)$(INCLUDEDIR) $(DESTDIR)$(INCLUDEDIR)/umber $(DESTDIR)$(LIBDIR) $(DESTDIR)$(PKGCONFIGDIR)
	install -m 644 include/umber.h include/umber_vulkan.h include/umber_webgpu.h $(DESTDIR)$(INCLUDEDIR)/
	install -m 644 extensions/inspector/inspector.h $(DESTDIR)$(INCLUDEDIR)/umber/inspector.h
	install -m 644 extensions/autopsy/autopsy.h $(DESTDIR)$(INCLUDEDIR)/umber/autopsy.h
	install -m 644 extensions/material_ref/material_ref.h $(DESTDIR)$(INCLUDEDIR)/umber/material_ref.h
	install -m 644 extensions/gate/gate.h $(DESTDIR)$(INCLUDEDIR)/umber/gate.h
	install -m 644 extensions/cpu/cpu.h $(DESTDIR)$(INCLUDEDIR)/umber/cpu.h
	install -m 644 extensions/studio/studio.h extensions/studio/studio_pins.h \
		extensions/studio/studio_isolate.h extensions/studio/studio_thumb.h \
		extensions/studio/studio_questions.h extensions/studio/studio_sdl.h $(DESTDIR)$(INCLUDEDIR)/umber/
	install -m 644 $(OUT)/libumber.a $(OUT)/libumber_inspector.a $(OUT)/libumber_autopsy.a \
		$(OUT)/libumber_material_ref.a $(OUT)/libumber_gate.a $(OUT)/libumber_cpu.a \
		$(OUT)/libumber_studio.a $(DESTDIR)$(LIBDIR)/
	install -m 644 $(OUT)/umber.pc $(DESTDIR)$(PKGCONFIGDIR)/umber.pc

check-style:
	python3 scripts/check-style.py

check-clang:
	@$(MAKE) --no-print-directory CC=clang OUT=$(OUT)/clang all

check-shaders:
	./shaders/generate.sh --check

check-install:
	@stage=$$(mktemp -d) && trap 'rm -rf "$$stage"' EXIT && \
	$(MAKE) --no-print-directory OUT="$$stage/build" all && \
	$(MAKE) --no-print-directory OUT="$$stage/build" PREFIX="$$stage/prefix" \
		LIBDIR="$$stage/prefix/lib64" INCLUDEDIR="$$stage/prefix/headers" install && \
	export PKG_CONFIG_PATH="$$stage/prefix/lib64/pkgconfig" && \
	test "$$(pkg-config --variable=prefix umber)" = "$$stage/prefix" && \
	test "$$(pkg-config --variable=libdir umber)" = "$$stage/prefix/lib64" && \
	test "$$(pkg-config --variable=includedir umber)" = "$$stage/prefix/headers" && \
	printf '%s\n' \
	  '#include <umber.h>' \
	  '#include <umber/inspector.h>' \
	  '#include <umber/autopsy.h>' \
	  '#include <umber/material_ref.h>' \
	  '#include <umber/gate.h>' \
	  '#include <umber/cpu.h>' \
	  '#include <umber/studio.h>' \
	  '#include <umber/studio_pins.h>' \
	  '#include <umber/studio_isolate.h>' \
	  '#include <umber/studio_thumb.h>' \
	  '#include <umber/studio_questions.h>' \
	  '#include <string.h>' \
	  'int main(void) {' \
	  '  char why[128] = "";' \
	  '  if (strcmp(UMBER_VERSION, "$(VERSION)") != 0) return 2;' \
	  '  if (strcmp(umber_autopsy_kind_name(UMBER_LENS), "lens") != 0) return 5;' \
	  '  umber_rect r = umber_snap_rect(10.5f, 0.5f, 75.0f, 10.0f, 1.0f, 1.0f);' \
	  '  int32_t clip[4] = {0}; float px = 0.0f, py = 0.0f;' \
	  '  umber_snap_clip(10.5f, 0.5f, 75.0f, 10.0f, 1.0f, 1.0f, clip);' \
	  '  umber_logical_to_pixel(10.0f, 20.0f, 1.5f, 2.0f, &px, &py);' \
	  '  if (umber_snap_edge(85.5f, 1.0f) != 85.0f || umber_snap_text_scale(1001.0f / 801.0f, 801.0f, 0.0f) != 1.25f ||' \
	  '      r.x != 10.0f || clip[2] != 75 || px != 15.0f || py != 40.0f ||' \
	  '      umber_target_wait_presents(NULL, 1, 0) != 1 ||' \
	  '      !umber_rect_contains_pixel(r, 10.0f, 0.0f) || umber_rect_contains_pixel(r, 85.0f, 0.0f) ||' \
	  '      umber_grapheme_next("ab", 2, 0) != 1 || umber_word_next("ab cd", 5, 0) != 2) return 7;' \
	  '  umber_target_set_stale_check(NULL, NULL, NULL);' \
	  '  umber_backend_info binfo = {0};' \
	  '  if (umber_backend_query_info(NULL, &binfo) != 0 || umber_query_backend_info(NULL, &binfo) != 0 ||' \
	  '      umber_poll_record(NULL, NULL) != UMBER_POLL_ERROR || UMBER_RECORD_OUT_OF_DATE != 128) return 11;' \
	  '  umber_lens_estimate_input li = {.w = 64.0f, .h = 64.0f, .lens = {.deviation = 4.0f, .opacity = 1.0f}};' \
	  '  umber_lens_estimate le = umber_estimate_lens(&li);' \
	  '  if (le.outcome != UMBER_LENS_GLASS || le.bytes == 0u || UMBER_LENS_BUDGET_BYTES != (UINT64_C(128) << 20)) return 12;' \
	  '  if (umber_text_continuous(NULL)) return 13;' \
	  '  if (umber_image_was_lost(NULL, 1u) != 0 || umber_image_ex(NULL, 1u, 1, 1, NULL, UMBER_IMAGE_OPAQUE | UMBER_IMAGE_VOLATILE) != 0 ||' \
	  '      umber_image_subrect(NULL, 1u, 0, 0, 1, 1, NULL, UMBER_IMAGE_TRANSPARENT) != 0 ||' \
	  '      umber_image_take(NULL, 1u, 1, 1, NULL, NULL, NULL, 0u) != 0) return 14;' \
	  '  umber_ref_material mat = umber_ref_default_material();' \
	  '  if (mat.ior < 1.0f) return 6;' \
	  '  umber_gate_layout gl = umber_gate_layout_for(&mat, 8.0f, 0.0f, 0.0f);' \
	  '  umber_gate_governor gov; umber_gate_governor_init(&gov, NULL);' \
	  '  if (gl.w != 96 || gl.h != 48 || umber_gate_governor_observe(&gov, 400000u, 1u) != UMBER_GLASS_FULL) return 9;' \
	  '  umber_cpu *cpu = umber_cpu_open(NULL, 0, why, sizeof why);' \
	  '  if (!cpu) return 10;' \
	  '  umber_cpu_close(cpu);' \
	  '  umber *g = umber_open(NULL, NULL, 0, why, sizeof why);' \
	  '  if (!g) return 3;' \
	  '  umber_inspector *ins = umber_inspector_open(g, 0, 1.0f);' \
	  '  if (!ins) { umber_close(g); return 4; }' \
	  '  umber_studio_config cfg = {.measure_core = g};' \
	  '  umber_studio_ctx *st = umber_studio_open(&cfg);' \
	  '  umber_studio_pins *pins = umber_studio_pins_open();' \
	  '  umber_studio_isolate *iso = umber_studio_isolate_open();' \
	  '  umber_studio_thumb *th = umber_studio_thumb_open();' \
	  '  umber_studio_questions *qs = umber_studio_questions_open();' \
	  '  umber_studio_questions_close(qs);' \
	  '  if (!st || !pins || !iso || !th) return 8;' \
	  '  umber_studio_thumb_close(th); umber_studio_isolate_close(iso);' \
	  '  umber_studio_pins_close(pins); umber_studio_close(st);' \
	  '  umber_inspector_close(ins); umber_close(g); return 0;' \
	  '}' > "$$stage/consumer.c" && \
	$(CC) -std=c11 -Wall -Wextra -Werror "$$stage/consumer.c" \
		$$(pkg-config --cflags --static umber) \
		$$(pkg-config --libs-only-L umber) -lumber_studio -lumber_inspector -lumber_autopsy -lumber_gate -lumber_cpu -lumber_material_ref \
		$$(pkg-config --static --libs umber) \
		-o "$$stage/consumer" && \
	"$$stage/consumer" && \
	echo "INSTALL CHECK OK"

test: all sanitized
	OUT=$(OUT) CC=$(CC) python3 tests/run.py

check: check-style test check-install

clean:
	rm -rf $(OUT)

FORCE:

.PHONY: FORCE all libs sanitized sanitized-libs install check-style check-clang check-shaders check-install test check clean
