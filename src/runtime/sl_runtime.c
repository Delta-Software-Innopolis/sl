#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void print_integer(int64_t value) { printf("%" PRId64 "\n", value); }

void print_real(double value) { printf("%.17g\n", value); }

void print_boolean(bool value) { puts(value ? "true" : "false"); }

void sl_rt_arg_count(int argc, int expected) {
    int actual = argc > 0 ? argc - 1 : 0;

    if (actual == expected) return;

    fprintf(stderr, "sl: expected %d command-line argument%s, got %d\n",
            expected, expected == 1 ? "" : "s", actual);
    exit(2);
}

static void SLArgumentError(const char* name, int index, const char* expected,
                            const char* text) {
    if (name && *name)
        fprintf(stderr, "sl: argument %d (%s): expected %s, got '%s'\n", index,
                name, expected, text);
    else
        fprintf(stderr, "sl: argument %d: expected %s, got '%s'\n", index,
                expected, text);

    exit(2);
}

int64_t sl_rt_arg_integer(const char* text, const char* name, int index) {
    char* end = NULL;
    errno = 0;

    long long value = strtoll(text, &end, 10);

    if (errno == ERANGE || end == text || *end != '\0')
        SLArgumentError(name, index, "an integer", text);

    return (int64_t)value;
}

double sl_rt_arg_real(const char* text, const char* name, int index) {
    char* end = NULL;

    double value = strtod(text, &end);

    if (end == text || *end != '\0')
        SLArgumentError(name, index, "a real", text);

    return value;
}

bool sl_rt_arg_boolean(const char* text, const char* name, int index) {
    if (!strcmp(text, "true")) return true;
    if (!strcmp(text, "false")) return false;

    SLArgumentError(name, index, "true or false", text);
    return false;
}
