#include <stdio.h>
#include <sys/stat.h>

#include "codegen/codegen.h"
#include "sl.h"

static const char usage[] =
    "usage: sl [--emit-llvm | -c | --dump-tokens | --dump-ast | "
    "--dump-semantic-ast | --call <routine>] [--parser-trace] input.sl "
    "[-o output]\n"
    "       --dump-tokens        print tokens produced by the lexer\n"
    "       --dump-ast           print the AST after parsing\n"
    "       --dump-semantic-ast  print the AST after semantic analysis\n"
    "       --parser-trace       print parser traceback on syntax errors\n"
    "       --call selects the entry routine; its arguments are passed on "
    "the compiled program's command line\n";

static char* SLDefaultOutput(const char* input, SLCodegenOutput mode) {
    if (mode == SL_OUTPUT_EXECUTABLE) return strdup("a.out");

    const char* slash = strrchr(input, '/');
    const char* base = slash ? slash + 1 : input;
    const char* dot = strrchr(base, '.');

    size_t stem = dot && dot != base ? (size_t)(dot - base) : strlen(base);

    const char* suffix = mode == SL_OUTPUT_OBJECT ? ".o" : ".ll";

    char* path = malloc(stem + strlen(suffix) + 1);

    if (path) {
        memcpy(path, base, stem);
        strcpy(path + stem, suffix);
    }

    return path;
}

int main(int argc, char** argv) {
    SLCodegenOptions options = {.output = SL_OUTPUT_EXECUTABLE};

    char* input = NULL;
    bool dump_tokens = false, dump_ast = false, dump_semantic_ast = false;
    bool parser_trace = false, mode_selected = false, positional = false;

    for (int i = 1; i < argc; ++i) {
        char* arg = argv[i];

        if (positional || arg[0] != '-') {
            if (input) goto invalid;

            input = arg;
        } else if (!strcmp(arg, "--")) {
            positional = true;
        } else if (!strcmp(arg, "-o")) {
            if (options.output_path || ++i == argc || !*argv[i]) goto invalid;

            options.output_path = argv[i];
        } else if (!strcmp(arg, "--call")) {
            if (options.entry || ++i == argc || !*argv[i]) goto invalid;
            options.entry = argv[i];
        } else if (!strcmp(arg, "--dump-tokens")) {
            dump_tokens = true;
        } else if (!strcmp(arg, "--dump-ast")) {
            dump_ast = true;
        } else if (!strcmp(arg, "--dump-semantic-ast")) {
            dump_semantic_ast = true;
        } else if (!strcmp(arg, "--parser-trace")) {
            parser_trace = true;
        } else if (!strcmp(arg, "--help")) {
            fputs(usage, stdout);

            return 0;
        } else {
            if (mode_selected) goto invalid;

            mode_selected = true;

            if (!strcmp(arg, "--emit-llvm"))
                options.output = SL_OUTPUT_LLVM_IR;
            else if (!strcmp(arg, "-c"))
                options.output = SL_OUTPUT_OBJECT;
            else
                goto invalid;
        }
    }

    bool dumping = dump_tokens || dump_ast || dump_semantic_ast;

    if (!input || (dumping && (mode_selected || options.output_path)))
        goto invalid;

    SLCompilerState* state = SLInitCompilerState(input);
    if (!state) return 1;

    char* default_path = NULL;
    int exit_code = 1;

    SLTokenReader* reader = NULL;
    SLProgram* program = NULL;

    SLSemanticState sem_state = {
        .compiler_state = state,
    };

    SLOptStats opt_stats = {0};

    if (!SLScanText(state)) {
        goto cleanup;
    }

    if (dump_tokens) SLTokenArrayDebugPrint(&state->tokens, stdout);

    if (!dumping || dump_ast || dump_semantic_ast) {
        reader = SLInitTokenReader(state);

        if (reader == NULL) {
            goto cleanup;
        }

        program = SLParseProgram(reader);

        if (program == NULL) {
            SLErrorPrint(&reader->error, stderr, state->filename, state->text,
                         (size_t)state->text_size, parser_trace);
            goto cleanup;
        }

        if (dump_ast) SLProgramDebugPrint(program);
    }

    if (dumping && !dump_semantic_ast) {
        exit_code = 0;
        goto cleanup;
    }

    if (dump_semantic_ast) {
        if (!SLAnalyzeProgram(&sem_state, program) ||
            !SLRunChecks(&sem_state, program)) {
            SLSemanticErrorPrint(&sem_state, stderr);
            goto cleanup;
        }

        SLProgramDebugPrint(program);
        exit_code = 0;
        goto cleanup;
    }

    if (!SLAnalyzeAndOptimize(&sem_state, program, &opt_stats)) {
        SLSemanticErrorPrint(&sem_state, stderr);
        goto cleanup;
    }

    if (!options.output_path) {
        default_path = SLDefaultOutput(input, options.output);

        if (!default_path) {
            fputs("sl: out of memory choosing output path\n", stderr);
            goto cleanup;
        }

        options.output_path = default_path;
    }

    struct stat source, dest;

    if (!fstat(fileno(state->input), &source) &&
        !stat(options.output_path, &dest) && source.st_dev == dest.st_dev &&
        source.st_ino == dest.st_ino) {
        fputs("sl: input and output refer to the same file\n", stderr);

        goto cleanup;
    }

    SLCodegenError error;

    if (!SLGenerateCode(program, &sem_state, &options, &error)) {
        if (error.span.begin.line)
            fprintf(stderr, "%s:%d:%d: %s\n", input, error.span.begin.line,
                    error.span.begin.position, error.message);
        else
            fprintf(stderr, "sl: %s\n", error.message);
        goto cleanup;
    }

    exit_code = 0;

cleanup:
    free(default_path);
    SLFreeSemanticState(&sem_state);
    SLFreeProgram(program);

    free(reader);
    free(state->tokens.items);
    free(state->text);
    fclose(state->input);
    free(state);

    return exit_code;

invalid:
    fputs(usage, stderr);
    return 1;
}
