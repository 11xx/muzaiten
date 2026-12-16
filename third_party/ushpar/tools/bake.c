#include <ushpar/bake.h>
#include <ushpar/compiler.h>
#include <ushpar/player_contract.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool build(const char *path, const char *name, char *text, usp_program *plan) {
    FILE *file = fopen(path, "rb");
    if (!file) {
        perror(path);
        return false;
    }
    size_t n = fread(text, 1, USP_PACKAGE_SOURCE_MAX + 1, file);
    bool read_ok = !ferror(file) && n <= USP_PACKAGE_SOURCE_MAX;
    if (fclose(file) || !read_ok) {
        fprintf(stderr, "%s: could not read a complete design\n", path);
        return false;
    }
    usp_error e = {0};
    size_t count;
    const usp_signal *signals = gw_signals(&count);
    if (!usp_compile(text, n, signals, count, plan, NULL, &e) || !gw_validate(plan, NULL, &e)) {
        fprintf(stderr, "%s:%u:%u %s\n", path, e.where.line, e.where.column, e.message);
        return false;
    }
    if (strcmp(plan->manifest.id, name) || strcmp(gw_style_id(gw_program_style(plan)), name)) {
        fprintf(stderr, "%s: file, style and identity differ\n", path);
        return false;
    }
    char symbol[64];
    snprintf(symbol, sizeof symbol, "gw_load_%s", name);
    return usp_bake_c(stdout, plan, symbol) && fflush(stdout) == 0;
}
int main(int argc, char **argv) {
    if (argc != 3) {
        fputs("Expected a design path and an identifier\n", stderr);
        return 2;
    }
    char *text = malloc(USP_PACKAGE_SOURCE_MAX + 1);
    usp_program *p = malloc(sizeof *p);
    bool ok = text && p && build(argv[1], argv[2], text, p);
    free(p);
    free(text);
    return ok ? 0 : 1;
}
