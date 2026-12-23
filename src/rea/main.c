/*
 * Licensed under the Apache License, Version 2.0; see LICENSE.
 *
 * Earlier versions were released under the MIT License, and versions prior
 * to 2.22 under the Unlicense.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <ctype.h>
#include <unistd.h>
#include <signal.h>
#include "vm/vm.h"
#include "vm/vm_native.h"
#include "vm/vm_fx_policy.h"
#include "ext_builtins/plugin_loader.h"
#include "core/cache.h"
#include "core/bundle.h"
#include "core/utils.h"
#include "core/preproc.h"
#include "core/build_info.h"
#include "symbol/symbol.h"
#include <fcntl.h>
#include <errno.h>
#include "core/globals.h"
#include "ast/ast.h"
#include "compiler/bytecode.h"
#include "compiler/bytecode_link.h"
#include "compiler/compiler.h"
#include "compiler/explore.h"
#include "vm/step.h"
#include "backend_ast/builtin.h"
#include "common/frontend_kind.h"
#include "rea/builtins/thread.h"
#include "rea/parser.h"
#include "rea/state.h"
#include "rea/semantic.h"
#include "rea/frontend_hooks.h"
#include "ext_builtins/dump.h"
#include "common/path_virtualization.h"

#ifndef PSCAL_FRONTEND_MAIN_NAME
#define PSCAL_FRONTEND_MAIN_NAME rea_main
#endif

#ifndef PSCAL_FRONTEND_KIND
#define PSCAL_FRONTEND_KIND FRONTEND_KIND_REA
#endif

#ifndef PSCAL_FRONTEND_DISPLAY_NAME
#define PSCAL_FRONTEND_DISPLAY_NAME "Rea"
#endif

#ifndef PSCAL_FRONTEND_USAGE_NAME
#define PSCAL_FRONTEND_USAGE_NAME "rea"
#endif

#ifndef PSCAL_FRONTEND_COMPILER_ID
#define PSCAL_FRONTEND_COMPILER_ID "rea"
#endif

/* The per-front-end entry points (parse, semantic analysis, module access, ...)
 * are reached through the reaFrontend*() accessors in rea/frontend_hooks.h. The
 * plain Rea build needs no overrides; Aether installs them via reaSetFrontendHooks(). */

static void initSymbolSystem(void) {
    globalSymbols = createHashTable();
    constGlobalSymbols = createHashTable();
    procedure_table = createHashTable();
    insertStandardStreamSymbols();
    current_procedure_table = procedure_table;
}

static PSCAL_THREAD_LOCAL VM *g_sigint_vm = NULL;

static void reaHandleSigint(int signo) {
    (void)signo;
    if (g_sigint_vm) {
        g_sigint_vm->abort_requested = true;
        g_sigint_vm->exit_requested = true;
        g_sigint_vm->ended_by_interrupt = true;
    }
}

static void reaInstallSigint(void) {
#if defined(PSCAL_TARGET_IOS)
    /* iOS owns SIGINT centrally (kept BLOCKED on every thread; a foreground
     * Ctrl-C is consumed by the tool-runner sigwait catcher -> SIGUSR1 worker
     * poke -> siglongjmp, plus the VM abort flag the VM polls). Unblocking
     * SIGINT or installing a competing per-frontend handler here reopened the
     * race that left SIGINT at SIG_DFL and killed the shell, so this is a
     * no-op. */
    (void)reaHandleSigint;
#else
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = reaHandleSigint;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
#endif
}

typedef struct {
    const char *source;
    int line, line_start, seen;
} ExplorePlace;

static void exploreToken(void *context, const char *start, size_t length, const char *kind) {
    ExplorePlace *place = context;
    int at = (int)(start - place->source);
    for (; place->seen < at; place->seen++) {
        if (place->source[place->seen] == '\n') {
            place->line++;
            place->line_start = place->seen + 1;
        }
    }
    pscalExploreToken(place->line, at - place->line_start + 1, at, (int)length, kind);
}

/* The source's tokens, for --explore: the parser takes its own as it goes. */
static void exploreTokens(const char *source) {
    ExplorePlace place = {source, 1, 0, 0};
    pscalExploreTokensBegin();
    if (!reaFrontendReadTokens(source, exploreToken, &place)) {
        ReaLexer lexer;
        reaInitLexer(&lexer, source);
        for (ReaToken token = reaNextToken(&lexer); token.type != REA_TOKEN_EOF; token = reaNextToken(&lexer)) {
            exploreToken(&place, token.start, token.length, reaTokenTypeToString(token.type));
        }
    }
    pscalExploreTokensEnd();
}

static const char *const REA_USAGE =
    "Usage: " PSCAL_FRONTEND_USAGE_NAME " <options> <source> [program_parameters...]\n"
    "   Options:\n"
    "     -v, --version          Display version.\n"
    "     --dump-ast-json        Dump AST to JSON and exit.\n"
#ifdef PSCAL_FRONTEND_HAS_REWRITE_DUMP
    "     --dump-rewrite         Dump frontend-rewritten source and exit.\n"
#endif
    "     --dump-bytecode        Dump compiled bytecode before execution.\n"
    "     --dump-bytecode-only   Dump compiled bytecode and exit (no execution).\n"
    "     --explore=FILE         Write every step of the compile to FILE as JSON (tokens, trees, bytecode;\n"
    "                            \"-\" for standard output) and exit (no execution).\n"
    "     --step=FILE            Write the VM's state to FILE as JSON before each instruction it stops at.\n"
    "     --step-from=FILE       Take how far to go next from FILE: step, line, over, out, run, ...\n"
    "     --no-run               Compile but skip VM execution.\n"
    "     --dump-ext-builtins    List extended builtin inventory and exit.\n"
    "     --no-cache             Compile fresh; neither read nor write cached bytecode.\n"
    "     --native               Translate the program to C, compile it with the system C compiler\n"
    "                            (cached in ~/.pscal/native_cache) and run that; the VM if it fails.\n"
    "     -O0                    Turn off compiler and VM optimizations (debugging, A/B timing); implies --no-cache.\n"
    "     --prune-cache          Remove cached bytecode whose source file is gone, then exit.\n"
    "     --verbose              Print compilation/cache status messages.\n"
#if PSCAL_FRONTEND_KIND == FRONTEND_KIND_AETHER
    "     --verbose-compat       Print Aether compatibility warnings such as ignored missing imports.\n"
    "     --check-cost           Time each call of a fn with an @cost budget in ms or s; warn at exit\n"
    "                            on stderr for each budget a call ran over (implies --no-cache).\n"
#endif
    "     --strict               Enable strict parser checks for top-level structure.\n"
    "     --diagnostics-json     Emit compiler diagnostics as JSON on failure.\n"
    "     --diagnostics-toon     Emit compiler diagnostics as TOON on failure.\n"
    "     --vm-trace-head=N      Trace first N instructions in the VM (also enabled by '{trace on}' in source).\n"
    "     --bundle [-o <out>]    Write the program as one executable (this frontend plus its bytecode)\n"
    "                            instead of running it; <out> defaults to the source name without extension.\n"
    "     --build [-o <out>]     As --bundle, and the program translated to C and compiled with the system\n"
    "                            C compiler goes in too; the executable runs that, with no compiler needed.\n"
    "     --deny LIST            Refuse builtins of these effect classes: io,net,proc,clock,random,ext,sys,all.\n"
    "     --fx-record FILE       Record the results of effectful builtins to FILE.\n"
    "     --fx-replay FILE       Replay effectful builtins from a recorded FILE.\n"
    "\n"
    "   Thread helpers available to JSON snippets and the REPL:\n"
    "     thread_spawn_named(target, name, ...)  Launch allow-listed builtin on worker thread.\n"
    "     thread_pool_submit(target, name, ...) Queue work on the shared pool for asynchronous execution.\n"
    "     thread_pause/resume/cancel(handle)    Control pooled workers (returns 1 on success).\n"
    "     thread_get_status(handle, drop)       Inspect success flags (drop non-zero releases the slot).\n"
    "     thread_stats()                        Array of records summarizing pool usage.\n";

static const char *const kReaCompilerId = PSCAL_FRONTEND_COMPILER_ID;

/* The builtins a program compiles against and runs with. */
static void reaRegisterFrontendBuiltins(void) {
    registerAllBuiltins();
    reaRegisterThreadBuiltins();
    /* memory stream helpers */
    registerBuiltinFunction("mstreamappendbyte", AST_FUNCTION_DECL, NULL);
    /* C-like style cast helpers */
    registerBuiltinFunction("int", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunction("double", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunction("float", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunction("char", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunction("bool", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunction("byte", AST_FUNCTION_DECL, NULL);
    /* synonyms to avoid keyword collisions */
    registerBuiltinFunction("toint", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunction("todouble", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunction("tofloat", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunction("tochar", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunction("tobool", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunction("tobyte", AST_FUNCTION_DECL, NULL);
}

#ifndef PSCAL_NO_CLI_ENTRYPOINTS
/* Set by main() when this executable is a bundle (core/bundle.h); the entry
 * point then runs the program it carries instead of reading options. */
static PSCAL_THREAD_LOCAL PscalBundle *s_self_bundle = NULL;
#endif

typedef struct DiagnosticCapture {
    int enabled;
    int saved_stderr_fd;
    FILE *tmp;
} DiagnosticCapture;

typedef struct ParsedDiagnostic {
    char *file;
    int line;
    char *phase;
    char *kind;
    char *code;
    char *message;
    char *hint;
    char *raw;
    int is_warning; /* the line read `path:line: warning: ...` */
} ParsedDiagnostic;

typedef struct RuntimeLocationInfo {
    size_t offset;
    int line;
} RuntimeLocationInfo;

static void freeParsedDiagnosticFields(ParsedDiagnostic *diag) {
    free(diag->file);
    free(diag->phase);
    free(diag->kind);
    free(diag->code);
    free(diag->message);
    free(diag->hint);
    free(diag->raw);
}

static void freeParsedDiagnostics(ParsedDiagnostic *items, int count) {
    if (!items) return;
    for (int i = 0; i < count; i++) {
        freeParsedDiagnosticFields(&items[i]);
    }
    free(items);
}

static char *diagDupRange(const char *start, const char *end) {
    if (!start || !end || end < start) return NULL;
    size_t len = (size_t)(end - start);
    char *copy = (char *)malloc(len + 1);
    if (!copy) return NULL;
    memcpy(copy, start, len);
    copy[len] = '\0';
    return copy;
}

static const char *trimEnd(const char *start, const char *end) {
    while (end > start && (end[-1] == '\n' || end[-1] == '\r' ||
                           end[-1] == ' ' || end[-1] == '\t')) {
        end--;
    }
    return end;
}

static int diagnosticCaptureBegin(DiagnosticCapture *capture) {
    if (!capture || !capture->enabled) return 1;
    capture->saved_stderr_fd = dup(STDERR_FILENO);
    if (capture->saved_stderr_fd < 0) {
        return 0;
    }
    capture->tmp = tmpfile();
    if (!capture->tmp) {
        close(capture->saved_stderr_fd);
        capture->saved_stderr_fd = -1;
        return 0;
    }
    fflush(stderr);
    if (dup2(fileno(capture->tmp), STDERR_FILENO) < 0) {
        fclose(capture->tmp);
        capture->tmp = NULL;
        close(capture->saved_stderr_fd);
        capture->saved_stderr_fd = -1;
        return 0;
    }
    return 1;
}

static void diagnosticCaptureEnd(DiagnosticCapture *capture) {
    if (!capture || !capture->enabled) return;
    fflush(stderr);
    if (capture->saved_stderr_fd >= 0) {
        dup2(capture->saved_stderr_fd, STDERR_FILENO);
        close(capture->saved_stderr_fd);
        capture->saved_stderr_fd = -1;
    }
}

static char *diagnosticCaptureRead(DiagnosticCapture *capture) {
    long size;
    char *text;

    if (!capture || !capture->tmp) return NULL;
    fflush(capture->tmp);
    if (fseek(capture->tmp, 0, SEEK_END) != 0) return NULL;
    size = ftell(capture->tmp);
    if (size < 0) return NULL;
    if (fseek(capture->tmp, 0, SEEK_SET) != 0) return NULL;
    text = (char *)malloc((size_t)size + 1);
    if (!text) return NULL;
    if (size > 0 && fread(text, 1, (size_t)size, capture->tmp) != (size_t)size) {
        free(text);
        return NULL;
    }
    text[size] = '\0';
    return text;
}

static void diagnosticCaptureDispose(DiagnosticCapture *capture) {
    if (!capture) return;
    diagnosticCaptureEnd(capture);
    if (capture->tmp) {
        fclose(capture->tmp);
        capture->tmp = NULL;
    }
}

static void jsonWriteEscaped(FILE *out, const char *text) {
    const unsigned char *p = (const unsigned char *)(text ? text : "");
    fputc('"', out);
    while (*p) {
        switch (*p) {
            case '\\': fputs("\\\\", out); break;
            case '"': fputs("\\\"", out); break;
            case '\n': fputs("\\n", out); break;
            case '\r': fputs("\\r", out); break;
            case '\t': fputs("\\t", out); break;
            default:
                if (*p < 0x20) {
                    fprintf(out, "\\u%04x", *p);
                } else {
                    fputc(*p, out);
                }
                break;
        }
        p++;
    }
    fputc('"', out);
}

static void toonWriteEscaped(FILE *out, const char *text) {
    const unsigned char *p = (const unsigned char *)(text ? text : "");
    while (*p) {
        switch (*p) {
            case '\\': fputs("\\\\", out); break;
            case '"': fputs("\\\"", out); break;
            case '\n': fputs("\\n", out); break;
            case '\r': fputs("\\r", out); break;
            case '\t': fputs("\\t", out); break;
            default:
                fputc(*p, out);
                break;
        }
        p++;
    }
}

static void inferDiagnosticPhaseKind(const char *message, char **outPhase, char **outKind) {
    const char *phase = "compile";
    const char *kind = "generic";
    char labelBuf[48];

    if (message) {
        if (strstr(message, "parser error")) {
            /* Aether writes "Aether <kind> parser error: ..." (plain
             * "Aether parser error:" for kind parser), so the label is the kind,
             * lowercased (`TOON` -> `toon`). The old substring tests matched
             * "par" inside "parser" itself, so nearly every parser diagnostic
             * was kind "par", and "declaration" anywhere in the detail won. */
            phase = "parser";
            kind = "parser";
            const char *aether = strstr(message, "Aether ");
            const char *pe = strstr(message, " parser error");
            if (aether && pe && pe > aether + 7) {
                const char *s = aether + 7;
                size_t n = (size_t)(pe - s);
                bool ok = n < sizeof(labelBuf);
                for (size_t i = 0; ok && i < n; i++) {
                    unsigned char c = (unsigned char)s[i];
                    if (!(isalnum(c) || c == '-' || c == '_')) ok = false;
                    else labelBuf[i] = (char)tolower(c);
                }
                if (ok) {
                    labelBuf[n] = '\0';
                    kind = labelBuf;
                }
            }
        } else if (strstr(message, "Aether contract error")) {
            phase = "semantic";
            kind = "contract";
        } else if (strstr(message, "Aether effect error")) {
            phase = "semantic";
            kind = "effect";
        } else if (strstr(message, "Aether purity error")) {
            phase = "semantic";
            kind = "purity";
        } else if (strstr(message, "Aether import error")) {
            phase = "semantic";
            kind = "import";
        } else if (strstr(message, "Aether type error")) {
            phase = "semantic";
            kind = "type";
        } else if (strstr(message, "not in scope")) {
            phase = "semantic";
            kind = "scope";
        } else if (strstr(message, "not callable")) {
            phase = "semantic";
            kind = "call";
        } else if (strstr(message, "Not enough arguments") ||
                   strstr(message, "Too many arguments")) {
            phase = "semantic";
            kind = "arity";
        } else if (strstr(message, "Compilation failed")) {
            phase = "compile";
            kind = "compiler";
        }
    }

    *outPhase = diagDupRange(phase, phase + strlen(phase));
    *outKind = diagDupRange(kind, kind + strlen(kind));
}

static void extractDiagnosticCode(ParsedDiagnostic *diag) {
    const char *message;
    const char *close;
    const char *after;
    char *strippedMessage;

    if (!diag || !diag->message) {
        return;
    }
    if (diag->message[0] != '[') {
        /* No explicit [CODE] prefix. Fall back to the registered frontend's code
         * inference so a raw backend/codegen message -- e.g. the codegen
         * "Compiler error: Unknown field 'x'." that can slip past the semantic
         * FIELD-002 check, or any other uncoded-but-recognized message -- still
         * carries its code in --diagnostics-json. No-op when no frontend hook is
         * registered (plain rea) or the message matches no known pattern. */
        const char *inferred = reaFrontendInferDiagnosticCode(NULL, diag->message);
        if (inferred) {
            diag->code = diagDupRange(inferred, inferred + strlen(inferred));
        }
        return;
    }

    message = diag->message;
    close = strchr(message, ']');
    if (!close || close == message + 1) {
        return;
    }

    after = close + 1;
    if (*after == ' ') {
        after++;
    }

    diag->code = diagDupRange(message + 1, close);
    if (!diag->code) {
        free(diag->code);
        diag->code = NULL;
        return;
    }

    strippedMessage = diagDupRange(after, after + strlen(after));
    if (!strippedMessage) {
        free(diag->code);
        diag->code = NULL;
        return;
    }
    free(diag->message);
    diag->message = strippedMessage;
}

/* A `warning: ` after the location is the line's severity, not its message:
 * left in, the [CODE] after it went unread, so every warning printed before a
 * compile error (NARROW-001, PARAM-001, IMP-001) was an entry with severity
 * error and code null. */
static const char *takeWarningPrefix(const char *message, ParsedDiagnostic *diag) {
    if (strncmp(message, "warning: ", 9) == 0) {
        diag->is_warning = 1;
        return message + 9;
    }
    return message;
}

static ParsedDiagnostic parseDiagnosticLine(const char *line) {
    ParsedDiagnostic diag = {0};
    const char *firstColon;
    const char *secondColon;
    char *endptr = NULL;

    if (!line) return diag;
    diag.raw = diagDupRange(line, line + strlen(line));

    firstColon = strchr(line, ':');
    if (firstColon && firstColon[1] && isdigit((unsigned char)firstColon[1])) {
        long parsedLine;
        secondColon = strchr(firstColon + 1, ':');
        if (secondColon) {
            parsedLine = strtol(firstColon + 1, &endptr, 10);
            if (endptr == secondColon) {
                const char *message = secondColon + 1;
                while (*message == ' ') message++;
                message = takeWarningPrefix(message, &diag);
                diag.file = diagDupRange(line, firstColon);
                diag.line = (int)parsedLine;
                diag.message = diagDupRange(message, message + strlen(message));
                extractDiagnosticCode(&diag);
                inferDiagnosticPhaseKind(diag.message, &diag.phase, &diag.kind);
                return diag;
            }
        }
    }

    if (line[0] == 'L' && isdigit((unsigned char)line[1])) {
        long parsedLine = strtol(line + 1, &endptr, 10);
        if (endptr && endptr[0] == ':' && endptr[1] == ' ') {
            const char *message = takeWarningPrefix(endptr + 2, &diag);
            diag.line = (int)parsedLine;
            diag.message = diagDupRange(message, message + strlen(message));
            extractDiagnosticCode(&diag);
            inferDiagnosticPhaseKind(diag.message, &diag.phase, &diag.kind);
            return diag;
        }
    }

    diag.message = diagDupRange(line, line + strlen(line));
    extractDiagnosticCode(&diag);
    inferDiagnosticPhaseKind(diag.message, &diag.phase, &diag.kind);
    return diag;
}

static int parseRuntimeLocationLine(const char *line, RuntimeLocationInfo *info) {
    unsigned long long parsedOffset = 0;
    int parsedLine = 0;

    if (!line || !info) return 0;
    if (sscanf(line, "[Error Location] Offset: %llu, Line: %d", &parsedOffset, &parsedLine) == 2) {
        info->offset = (size_t)parsedOffset;
        info->line = parsedLine;
        return 1;
    }
    if (sscanf(line, "[Warning Location] Offset: %llu, Line: %d", &parsedOffset, &parsedLine) == 2) {
        info->offset = (size_t)parsedOffset;
        info->line = parsedLine;
        return 1;
    }
    return 0;
}

/* A `hint: ...` or `help: see <CODE> ...` line continues the diagnostic before
 * it: the hint replaces that entry's hint, and the help pointer is appended to
 * it after a "; " (a stray pointer with no entry before it is dropped). Returns
 * 1 when `line` was such a line, so the caller makes no entry of its own: as an
 * entry it was a junk record with code null and kind generic. */
static int foldDiagnosticContinuation(ParsedDiagnostic *items, int count, const char *line) {
    if (strncmp(line, "hint: ", 6) == 0) {
        if (count > 0) {
            free(items[count - 1].hint);
            items[count - 1].hint = diagDupRange(line + 6, line + strlen(line));
            return 1;
        }
        return 0;
    }
    if (strncmp(line, "help: ", 6) != 0) return 0;
    if (count > 0) {
        const char *text = line + 6;
        ParsedDiagnostic *prev = &items[count - 1];
        if (!prev->hint) {
            prev->hint = diagDupRange(text, text + strlen(text));
        } else {
            /* A hint that ends its sentence is followed by another, "See
             * SYN-001 in the Aether guide."; "...`.; see SYN-001 ..." read
             * as a slip (an Aether model tester's round 1204) */
            size_t hintLen = strlen(prev->hint);
            size_t textLen = strlen(text);
            char last = hintLen ? prev->hint[hintLen - 1] : '\0';
            bool sentence = last == '.' || last == '!' || last == '?';
            bool textEnds = textLen && strchr(".!?", text[textLen - 1]);
            size_t sep = sentence ? 1 : 2; /* " " or "; " */
            char *merged = (char *)malloc(hintLen + sep + textLen + 2);
            if (merged) {
                memcpy(merged, prev->hint, hintLen);
                if (sentence) {
                    merged[hintLen] = ' ';
                } else {
                    merged[hintLen] = ';';
                    merged[hintLen + 1] = ' ';
                }
                memcpy(merged + hintLen + sep, text, textLen + 1);
                if (sentence) {
                    merged[hintLen + sep] = (char)toupper((unsigned char)merged[hintLen + sep]);
                    if (!textEnds) {
                        merged[hintLen + sep + textLen] = '.';
                        merged[hintLen + sep + textLen + 1] = '\0';
                    }
                }
                free(prev->hint);
                prev->hint = merged;
            }
        }
    }
    return 1;
}

static ParsedDiagnostic *collectDiagnosticsFromText(const char *text, int *outCount) {
    ParsedDiagnostic *items = NULL;
    int count = 0;
    int capacity = 0;
    const char *cursor = text ? text : "";

    while (*cursor) {
        const char *lineStart = cursor;
        const char *lineEnd = cursor;
        const char *rawLineEnd;
        ParsedDiagnostic diag;

        while (*lineEnd && *lineEnd != '\n') lineEnd++;
        rawLineEnd = lineEnd;
        lineEnd = trimEnd(lineStart, lineEnd);
        if (lineEnd > lineStart) {
            char *line = diagDupRange(lineStart, lineEnd);
            if (line && foldDiagnosticContinuation(items, count, line)) {
                /* The standalone `help: see <CODE> ...` guide-pointer line that
                 * follows every coded diagnostic (aetherReportGuideHelp), and a
                 * hint: line, belong to the PRECEDING diagnostic. */
                free(line);
            } else if (line) {
                if (count == capacity) {
                    int newCap = capacity ? capacity * 2 : 8;
                    ParsedDiagnostic *resized =
                        (ParsedDiagnostic *)realloc(items, (size_t)newCap * sizeof(ParsedDiagnostic));
                    if (!resized) {
                        free(line);
                        freeParsedDiagnostics(items, count);
                        return NULL;
                    }
                    items = resized;
                    capacity = newCap;
                }
                diag = parseDiagnosticLine(line);
                items[count++] = diag;
                free(line);
            }
        }
        cursor = *rawLineEnd == '\0' ? rawLineEnd : rawLineEnd + 1;
    }

    if (outCount) *outCount = count;
    return items;
}

/* The warnings among `text`'s records. What a compile that succeeds prints
 * besides them (--verbose and --dump-bytecode lines) is not a diagnostic. */
static ParsedDiagnostic *collectWarningsFromText(const char *text, int *outCount) {
    int count = 0;
    int kept = 0;
    ParsedDiagnostic *items = collectDiagnosticsFromText(text, &count);

    for (int i = 0; i < count; i++) {
        if (items[i].is_warning) {
            items[kept++] = items[i];
        } else {
            freeParsedDiagnosticFields(&items[i]);
        }
    }
    if (kept == 0) {
        free(items);
        items = NULL;
    }
    if (outCount) *outCount = kept;
    return items;
}

static ParsedDiagnostic *collectRuntimeDiagnosticsFromText(const char *text,
                                                          const char *defaultFile,
                                                          int *outCount) {
    static const char kRuntimeText[] = "runtime";
    ParsedDiagnostic *items = NULL;
    int count = 0;
    int capacity = 0;
    const char *cursor = text ? text : "";

    while (*cursor) {
        const char *lineStart = cursor;
        const char *lineEnd = cursor;
        const char *rawLineEnd;
        RuntimeLocationInfo location = {0};

        while (*lineEnd && *lineEnd != '\n') lineEnd++;
        rawLineEnd = lineEnd;
        lineEnd = trimEnd(lineStart, lineEnd);
        if (lineEnd > lineStart) {
            char *line = diagDupRange(lineStart, lineEnd);
            if (!line) {
                freeParsedDiagnostics(items, count);
                return NULL;
            }
            if (parseRuntimeLocationLine(line, &location)) {
                if (count > 0) {
                    items[count - 1].line = location.line;
                }
                free(line);
            } else if (foldDiagnosticContinuation(items, count, line)) {
                /* A run-time error's hint: and help: lines (ARR-003, the
                 * AETH-RUNTIME-* math errors) used to be entries of their own,
                 * each with code null. */
                free(line);
            } else {
                ParsedDiagnostic diag;
                if (count == capacity) {
                    int newCap = capacity ? capacity * 2 : 4;
                    ParsedDiagnostic *resized =
                        (ParsedDiagnostic *)realloc(items, (size_t)newCap * sizeof(ParsedDiagnostic));
                    if (!resized) {
                        free(line);
                        freeParsedDiagnostics(items, count);
                        return NULL;
                    }
                    items = resized;
                    capacity = newCap;
                }
                diag = parseDiagnosticLine(line);
                free(diag.file);
                diag.file = defaultFile ? diagDupRange(defaultFile, defaultFile + strlen(defaultFile)) : NULL;
                free(diag.phase);
                diag.phase = diagDupRange(kRuntimeText, kRuntimeText + 7);
                free(diag.kind);
                diag.kind = diagDupRange(kRuntimeText, kRuntimeText + 7);
                items[count++] = diag;
                free(line);
            }
        }
        cursor = *rawLineEnd == '\0' ? rawLineEnd : rawLineEnd + 1;
    }

    if (outCount) *outCount = count;
    return items;
}

static void emitDiagnosticsJson(FILE *out, ParsedDiagnostic *items, int count) {
    fputs("[\n", out);
    for (int i = 0; i < count; i++) {
        ParsedDiagnostic *diag = &items[i];
        fputs(diag->is_warning ? "  {\"severity\":\"warning\"" : "  {\"severity\":\"error\"", out);
        fputs(",\"phase\":", out);
        jsonWriteEscaped(out, diag->phase ? diag->phase : "compile");
        fputs(",\"kind\":", out);
        jsonWriteEscaped(out, diag->kind ? diag->kind : "generic");
        fputs(",\"code\":", out);
        if (diag->code) {
            jsonWriteEscaped(out, diag->code);
        } else {
            fputs("null", out);
        }
        fputs(",\"file\":", out);
        if (diag->file) {
            jsonWriteEscaped(out, diag->file);
        } else {
            fputs("null", out);
        }
        fprintf(out, ",\"line\":%d", diag->line);
        fputs(",\"column\":null", out);
        fputs(",\"message\":", out);
        jsonWriteEscaped(out, diag->message ? diag->message : "");
        fputs(",\"hint\":", out);
        if (diag->hint) {
            jsonWriteEscaped(out, diag->hint);
        } else {
            fputs("null", out);
        }
        fputs(",\"raw\":", out);
        jsonWriteEscaped(out, diag->raw ? diag->raw : "");
        fputs("}", out);
        if (i + 1 < count) fputs(",", out);
        fputs("\n", out);
    }
    fputs("]\n", out);
}

static void emitDiagnosticsToon(FILE *out, ParsedDiagnostic *items, int count) {
    fprintf(out, "diagnostics[%d]{severity,phase,kind,code,file,line,column,message,hint,raw}:\n", count);
    for (int i = 0; i < count; i++) {
        ParsedDiagnostic *diag = &items[i];
        fputs("  \"", out);
        toonWriteEscaped(out, diag->is_warning ? "warning" : "error");
        fputs("\",\"", out);
        toonWriteEscaped(out, diag->phase ? diag->phase : "compile");
        fputs("\",\"", out);
        toonWriteEscaped(out, diag->kind ? diag->kind : "generic");
        fputs("\",\"", out);
        toonWriteEscaped(out, diag->code ? diag->code : "");
        fputs("\",\"", out);
        toonWriteEscaped(out, diag->file ? diag->file : "");
        fprintf(out, "\",%d,null,\"", diag->line);
        toonWriteEscaped(out, diag->message ? diag->message : "");
        fputs("\",\"", out);
        toonWriteEscaped(out, diag->hint ? diag->hint : "");
        fputs("\",\"", out);
        toonWriteEscaped(out, diag->raw ? diag->raw : "");
        fputs("\"\n", out);
    }
}

static void emitDiagnosticsFromText(FILE *out, const char *text, int asToon) {
    int count = 0;
    ParsedDiagnostic *items = collectDiagnosticsFromText(text, &count);

    if (!items && count == 0) {
        if (asToon) {
            fputs("diagnostics[0]{severity,phase,kind,code,file,line,column,message,hint,raw}:\n", out);
        } else {
            fputs("[]\n", out);
        }
        return;
    }

    if (asToon) {
        emitDiagnosticsToon(out, items, count);
    } else {
        emitDiagnosticsJson(out, items, count);
    }

    freeParsedDiagnostics(items, count);
}

/* `warnings` (the compile's, taken from the pending set) follow the run-time
 * records in the same array, so the first record is still the error. */
static void emitRuntimeDiagnosticsFromText(FILE *out,
                                           const char *text,
                                           const char *defaultFile,
                                           int asToon,
                                           ParsedDiagnostic *warnings,
                                           int warningCount) {
    int count = 0;
    ParsedDiagnostic *items = collectRuntimeDiagnosticsFromText(text, defaultFile, &count);

    if (warningCount > 0) {
        ParsedDiagnostic *merged =
            (ParsedDiagnostic *)realloc(items, (size_t)(count + warningCount) * sizeof(ParsedDiagnostic));
        if (merged) {
            memcpy(merged + count, warnings, (size_t)warningCount * sizeof(ParsedDiagnostic));
            free(warnings);
            items = merged;
            count += warningCount;
        } else {
            freeParsedDiagnostics(warnings, warningCount);
        }
    }

    if (!items && count == 0) {
        if (asToon) {
            fputs("diagnostics[0]{severity,phase,kind,code,file,line,column,message,hint,raw}:\n", out);
        } else {
            fputs("[]\n", out);
        }
        return;
    }

    if (asToon) {
        emitDiagnosticsToon(out, items, count);
    } else {
        emitDiagnosticsJson(out, items, count);
    }

    freeParsedDiagnostics(items, count);
}

/* The warnings of a program that compiled. They were captured with the rest of
 * the compile's stderr and printed only if the compile failed, so under
 * --diagnostics-json a program that compiled with NARROW-001 showed no warning
 * at all, neither as a record nor as text. They are held for the run: a run-time
 * error carries them in its array, otherwise they are an array of their own
 * after the run. halt() leaves through exit() from inside the VM, with stderr
 * still captured, so the VM's halt hook prints them then; per thread, since in
 * the iOS app a run is a thread, exit() unwinds only it, and the process lives
 * on. */
static PSCAL_THREAD_LOCAL ParsedDiagnostic *gPendingWarnings = NULL;
static PSCAL_THREAD_LOCAL int gPendingWarningCount = 0;
static PSCAL_THREAD_LOCAL int gPendingWarningsToon = 0;
static PSCAL_THREAD_LOCAL DiagnosticCapture *gPendingRunCapture = NULL;

static ParsedDiagnostic *takePendingWarnings(int *outCount) {
    ParsedDiagnostic *items = gPendingWarnings;
    *outCount = gPendingWarningCount;
    gPendingWarnings = NULL;
    gPendingWarningCount = 0;
    return items;
}

/* The program path and format a halt() at exit needs to report what the run
 * wrote to the captured stderr. */
static PSCAL_THREAD_LOCAL const char *gPendingRunPath = NULL;
static PSCAL_THREAD_LOCAL int gPendingRunToon = 0;

static bool textHasContent(const char *text) {
    for (const char *c = text; c && *c; c++) {
        if (!isspace((unsigned char)*c)) return true;
    }
    return false;
}

static void flushPendingWarnings(void) {
    int count = 0;
    ParsedDiagnostic *items;

    if (gPendingRunCapture) {
        /* halt() left through exit() with stderr still captured. Aether's
         * array-slice bounds and @pre/@post guards end that way (a write to
         * stderr, then halt(1)), and the capture was dropped: under
         * --diagnostics-json the run exited 1 with an empty stderr (a model
         * tester, 2026-12-01). What it captured is reported now. */
        DiagnosticCapture *capture = gPendingRunCapture;
        gPendingRunCapture = NULL;
        diagnosticCaptureEnd(capture);
        char *text = diagnosticCaptureRead(capture);
        if (textHasContent(text)) {
            int warningCount = 0;
            ParsedDiagnostic *warnings = takePendingWarnings(&warningCount);
            emitRuntimeDiagnosticsFromText(stderr, text, gPendingRunPath, gPendingRunToon,
                                           warnings, warningCount);
        }
        free(text);
        diagnosticCaptureDispose(capture);
    }
    items = takePendingWarnings(&count);
    if (count > 0) {
        if (gPendingWarningsToon) {
            emitDiagnosticsToon(stderr, items, count);
        } else {
            emitDiagnosticsJson(stderr, items, count);
        }
    }
    freeParsedDiagnostics(items, count);
}

#if !defined(PSCAL_TARGET_IOS)
/* On a command line the process ends with the run, and a library error's
 * exit(1) leaves the VM without halt(): an atexit handler prints what is held
 * then. Not in the iOS app, where a library error does not exit and the process
 * outlives every run (the umbrella's Tests/ios_host_statics.sh, 2026-12-10). */
static pthread_once_t gPendingFlushOnce = PTHREAD_ONCE_INIT;

static void registerPendingWarningsFlush(void) {
    atexit(flushPendingWarnings);
}
#endif

/* what halt() and, on a command line, exit() print: called while something is held */
static void armPendingFlush(void) {
    vmSetHaltHook(flushPendingWarnings);
#if !defined(PSCAL_TARGET_IOS)
    pthread_once(&gPendingFlushOnce, registerPendingWarningsFlush);
#endif
}

static void holdPendingWarnings(ParsedDiagnostic *items, int count, int asToon) {
    freeParsedDiagnostics(gPendingWarnings, gPendingWarningCount);
    gPendingWarnings = items;
    gPendingWarningCount = count;
    gPendingWarningsToon = asToon;
    if (count > 0) {
        armPendingFlush();
    }
}

static bool isUnitListFresh(List* unit_list, time_t cache_mtime) {
    if (!unit_list) return true;
#if defined(__APPLE__)
#define PSCAL_STAT_SEC(st)  ((st).st_mtimespec.tv_sec)
#else
#define PSCAL_STAT_SEC(st)  ((st).st_mtim.tv_sec)
#endif
    for (int i = 0; i < listSize(unit_list); i++) {
        char *used_unit_name = (char*)listGet(unit_list, i);
        if (!used_unit_name) continue;

        char lower_used_unit_name[MAX_SYMBOL_LENGTH];
        strncpy(lower_used_unit_name, used_unit_name, MAX_SYMBOL_LENGTH - 1);
        lower_used_unit_name[MAX_SYMBOL_LENGTH - 1] = '\0';
        for (int k = 0; lower_used_unit_name[k]; k++) {
            lower_used_unit_name[k] = tolower((unsigned char)lower_used_unit_name[k]);
        }

        char *unit_file_path = findUnitFile(lower_used_unit_name);
        if (!unit_file_path) continue;

        struct stat unit_stat;
        if (stat(unit_file_path, &unit_stat) != 0) {
            free(unit_file_path);
            return false;
        }
        if (cache_mtime <= PSCAL_STAT_SEC(unit_stat)) {
            free(unit_file_path);
            return false;
        }
        free(unit_file_path);
    }
#undef PSCAL_STAT_SEC
    return true;
}

static bool importsAreFresh(AST* node, time_t cache_mtime) {
    if (!node) return true;
    if (node->type == AST_USES_CLAUSE && node->unit_list) {
        if (!isUnitListFresh(node->unit_list, cache_mtime)) return false;
    }
    if (node->left && !importsAreFresh(node->left, cache_mtime)) return false;
    if (node->right && !importsAreFresh(node->right, cache_mtime)) return false;
    if (node->extra && !importsAreFresh(node->extra, cache_mtime)) return false;
    for (int i = 0; i < node->child_count; i++) {
        if (node->children[i] && !importsAreFresh(node->children[i], cache_mtime)) return false;
    }
    return true;
}

/*
 * Rea has its own native module system (module / #import, compiled via
 * compileModuleAST). The legacy Pascal-unit path that borrowed Pascal's
 * unitParser was unreachable here (Rea never populates AST_USES_CLAUSE.unit_list)
 * and has been removed, so Rea no longer depends on the Pascal front end.
 */
static void collectUsesClauses(AST* node, List* out) {
    if (!node) return;
    if (node->type == AST_IMPORT && node->token && node->token->value) {
        char *resolved = reaFrontendResolveImportPath(node->token->value);
        if (resolved) {
            listAppend(out, resolved);
            free(resolved);
        } else {
            listAppend(out, node->token->value);
        }
    }
    if (node->left) collectUsesClauses(node->left, out);
    if (node->right) collectUsesClauses(node->right, out);
    if (node->extra) collectUsesClauses(node->extra, out);
    for (int i = 0; i < node->child_count; i++) {
        if (node->children[i]) collectUsesClauses(node->children[i], out);
    }
}

int PSCAL_FRONTEND_MAIN_NAME(int argc, char **argv) {
#ifdef PSCAL_FRONTEND_INSTALL_HOOKS
    /* Install the active front end's hooks before the engine first uses them.
     * Declared via the macro so the engine needs no front-end header; the
     * explicit call also forces the installer's translation unit to link, which
     * a static-library build would otherwise drop. */
    void PSCAL_FRONTEND_INSTALL_HOOKS(void);
    PSCAL_FRONTEND_INSTALL_HOOKS();
#else
    /* A host that runs every front end in one process (iOS) still holds the
     * hooks of its last Aether run; Rea would parse through them. */
    reaSetFrontendHooks(NULL);
#endif
    /* Always start from a clean slate in case a prior in-process run aborted
     * early (e.g., exit()/halt during startup). */
    reaFrontendInvalidateGlobalState();

    /* Skip process-wide fd redirection on iOS; background jobs share descriptors with the shell. */
#if !defined(PSCAL_TARGET_IOS)
    const char *stdout_path = getenv("PSCALI_BG_STDOUT");
    const char *stdout_append = getenv("PSCALI_BG_STDOUT_APPEND");
    const char *stderr_path = getenv("PSCALI_BG_STDERR");
    const char *stderr_append = getenv("PSCALI_BG_STDERR_APPEND");
    if (stdout_path && *stdout_path) {
        int flags = O_CREAT | O_WRONLY | ((stdout_append && strcmp(stdout_append, "1") == 0) ? O_APPEND : O_TRUNC);
        int fd = open(stdout_path, flags, 0666);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            close(fd);
        }
    }
    if (stderr_path && *stderr_path) {
        int flags = O_CREAT | O_WRONLY | ((stderr_append && strcmp(stderr_append, "1") == 0) ? O_APPEND : O_TRUNC);
        int fd = open(stderr_path, flags, 0666);
        if (fd >= 0) {
            dup2(fd, STDERR_FILENO);
            close(fd);
        }
    } else if (stdout_path && *stdout_path && stderr_append && strcmp(stderr_append, "1") == 0) {
        dup2(STDOUT_FILENO, STDERR_FILENO);
    }
#endif

    FrontendKind previousKind = frontendPushKind(PSCAL_FRONTEND_KIND);
    gPscalOptDisabled = false;
#define REA_RETURN(value)                           \
    do {                                            \
        int __rea_rc = (value);                     \
        pscalExploreClose(__rea_rc == EXIT_SUCCESS); \
        if (reaSymbolStateActive) {                 \
            reaFrontendResetSymbolState();    \
            reaSymbolStateActive = false;           \
        }                                           \
        frontendPopKind(previousKind);              \
        return __rea_rc;                            \
    } while (0)

    const char *initTerm = getenv("PSCAL_INIT_TERM");
    if (initTerm && *initTerm && *initTerm != '0') {
        vmInitTerminalState();
    }

    int dump_ast_json = 0;
#ifdef PSCAL_FRONTEND_HAS_REWRITE_DUMP
    int dump_rewrite = 0;
#endif
    int dump_bytecode_flag = 0;
    int dump_bytecode_only_flag = 0;
    int no_run_flag = 0;
    int dump_ext_builtins = 0;
    int vm_trace_head = 0;
    int no_cache = 0;
    int prune_cache = 0;
#ifdef PSCAL_TARGET_IOS
    /* Cached bytecode compiled by a different app binary can drift out of sync
     * on iOS because tools run in-process. Default to fresh compiles unless the
     * user explicitly opts back in via REA_CACHE=1. */
    const char *rea_cache_env = getenv("REA_CACHE");
    if (!rea_cache_env || rea_cache_env[0] == '\0' || rea_cache_env[0] == '0') {
        no_cache = 1;
    }
#endif
    int verbose_flag = 0;
    int native_flag = 0;
    const char *explore_out = NULL;
    pscalStepReset();
    int build_flag = 0;
    int strict_mode = 0;
    int verbose_compat = 0;
    int diagnostics_json = 0;
    int diagnostics_toon = 0;
    int argi = 1;
    bool reaSymbolStateActive = false;
    /* Clear any stale compiler/unit state that might linger when invoked
     * repeatedly from the shell tool runner. */
    compilerResetState();
    if (!argv || argc <= 0) {
        REA_RETURN(vmExitWithCleanup(EXIT_FAILURE));
    }
#ifndef PSCAL_NO_CLI_ENTRYPOINTS
    if (s_self_bundle) {
        /* As a cached chunk runs below, with every word after argv[0] the program's. */
        PscalBundle *bundle = s_self_bundle;
        s_self_bundle = NULL;
        initSymbolSystem();
        reaSymbolStateActive = true;
        gSuppressWriteSpacing = (frontendGetKind() == FRONTEND_KIND_AETHER) ? 1 : 0;
        gUppercaseBooleans = 0;
        reaRegisterFrontendBuiltins();
        gParamCount = argc > 1 ? argc - 1 : 0;
        gParamValues = argc > 1 ? &argv[1] : NULL;
        BytecodeChunk chunk;
        initBytecodeChunk(&chunk);
        int status = EXIT_FAILURE;
        if (pscalBundleLoadChunk(bundle, &chunk)) {
            /* As a run from source, a run-time error starts "file:line:"; the
             * bundle keeps the source's file name for that. */
            if (bundle->source_name) setBytecodeChunkSourcePath(&chunk, bundle->source_name);
            if (bundle->native_size > 0) {
                char err[512];
                if (!vmNativeAttachEmbedded(&chunk, bundle->native_data, bundle->native_size, err, sizeof(err))) {
                    fprintf(stderr, "%s: %s; running in the VM.\n", argv[0], err);
                }
            }
            reaInstallSigint();
            VM vm;
            initVM(&vm);
            g_sigint_vm = &vm;
            InterpretResult result = interpretBytecode(&vm, &chunk, globalSymbols, constGlobalSymbols, procedure_table, 0);
            g_sigint_vm = NULL;
            bool interrupted = vmRunWasInterrupted(&vm);
            freeVM(&vm);
            status = interrupted ? 128 + SIGINT : (result == INTERPRET_OK ? EXIT_SUCCESS : EXIT_FAILURE);
        }
        freeBytecodeChunk(&chunk);
        freeProcedureTable();
        pscalBundleFree(bundle);
        REA_RETURN(vmExitWithCleanup(status));
    }
#endif
    const char *bundle_out = NULL;
    char *bundle_default_out = NULL;
    int bundle_flag = 0;
    while (argc > argi && argv && argv[argi] && argv[argi][0] == '-') {
        if (strcmp(argv[argi], "-h") == 0 || strcmp(argv[argi], "--help") == 0) {
            printf("%s", REA_USAGE);
            REA_RETURN(vmExitWithCleanup(EXIT_SUCCESS));
        } else if (strcmp(argv[argi], "-v") == 0 || strcmp(argv[argi], "--version") == 0) {
#ifdef PSCAL_RELEASE_LABEL
            /* A front end with a release label (Aether's RELEASE file, D75)
             * prints it after the date version, which stays the first token
             * after "Version:" for tools: "2026-10-20-11 (1.0-beta1)". */
            if (strcmp(pscal_git_tag_string(), "untagged") == 0)
                printf(PSCAL_FRONTEND_DISPLAY_NAME " Compiler Version: %s (%s)\n",
                       pscal_program_version_string(), PSCAL_RELEASE_LABEL);
            else
                printf(PSCAL_FRONTEND_DISPLAY_NAME " Compiler Version: %s (%s, latest tag: %s)\n",
                       pscal_program_version_string(), PSCAL_RELEASE_LABEL, pscal_git_tag_string());
#else
            printf(PSCAL_FRONTEND_DISPLAY_NAME " Compiler Version: %s (latest tag: %s)\n",
                   pscal_program_version_string(), pscal_git_tag_string());
#endif
            REA_RETURN(vmExitWithCleanup(EXIT_SUCCESS));
        } else if (strcmp(argv[argi], "--dump-ast-json") == 0) {
            dump_ast_json = 1;
#ifdef PSCAL_FRONTEND_HAS_REWRITE_DUMP
        } else if (strcmp(argv[argi], "--dump-rewrite") == 0) {
            dump_rewrite = 1;
#endif
        } else if (strcmp(argv[argi], "--dump-bytecode") == 0) {
            dump_bytecode_flag = 1;
        } else if (strcmp(argv[argi], "--dump-bytecode-only") == 0) {
            dump_bytecode_flag = 1;
            dump_bytecode_only_flag = 1;
        } else if (strncmp(argv[argi], "--explore=", 10) == 0) {
            explore_out = argv[argi] + 10;
            no_cache = 1;
        } else if (pscalStepOption(argv[argi])) {
            no_cache = 1;
        } else if (strcmp(argv[argi], "--no-run") == 0) {
            no_run_flag = 1;
        } else if (strcmp(argv[argi], "--dump-ext-builtins") == 0) {
            dump_ext_builtins = 1;
        } else if (strcmp(argv[argi], "--prune-cache") == 0) {
            prune_cache = 1;
        } else if (strcmp(argv[argi], "--no-cache") == 0) {
            no_cache = 1;
        } else if (strcmp(argv[argi], "-O0") == 0) {
            // Cached bytecode may come from an optimizing compile.
            gPscalOptDisabled = true;
            no_cache = 1;
        } else if (strcmp(argv[argi], "-O") == 0 || strcmp(argv[argi], "-O1") == 0) {
            gPscalOptDisabled = false;
        } else if (strcmp(argv[argi], "--verbose") == 0) {
            verbose_flag = 1;
        } else if (strcmp(argv[argi], "--native") == 0) {
            native_flag = 1;
        } else if (strcmp(argv[argi], "--build") == 0) {
            bundle_flag = 1;
            build_flag = 1;
        } else if (strcmp(argv[argi], "--verbose-compat") == 0 ||
                   strcmp(argv[argi], "--verbose-errors") == 0) {
            verbose_compat = 1;
#if PSCAL_FRONTEND_KIND == FRONTEND_KIND_AETHER
        } else if (strcmp(argv[argi], "--check-cost") == 0) {
            /* D118: the front end instruments @cost functions; the bytecode
             * differs, so never read or write the cache. */
            pscalSetCheckCost(true);
            no_cache = 1;
#endif
        } else if (strcmp(argv[argi], "--strict") == 0) {
            strict_mode = 1;
        } else if (strcmp(argv[argi], "--diagnostics-json") == 0) {
            diagnostics_json = 1;
        } else if (strcmp(argv[argi], "--diagnostics-toon") == 0) {
            diagnostics_toon = 1;
        } else if (strncmp(argv[argi], "--vm-trace-head=", 16) == 0) {
            vm_trace_head = atoi(argv[argi] + 16);
        } else if (strcmp(argv[argi], "--bundle") == 0) {
            bundle_flag = 1;
        } else if (strcmp(argv[argi], "-o") == 0 && argi + 1 < argc) {
            bundle_out = argv[++argi];
        } else if (pscalFxIsCliFlag(argv[argi])) {
            const char *fx_value = (argi + 1 < argc) ? argv[argi + 1] : NULL;
            if (!pscalFxHandleCliFlag(argv[argi], fx_value)) {
                REA_RETURN(vmExitWithCleanup(EXIT_FAILURE));
            }
            argi++;
        } else if (pscalExtIsCliFlag(argv[argi])) {
            const char *ext_value = (argi + 1 < argc) ? argv[argi + 1] : NULL;
            if (!pscalExtHandleCliFlag(argv[argi], ext_value)) {
                REA_RETURN(vmExitWithCleanup(EXIT_FAILURE));
            }
            argi++;
        } else {
            fprintf(stderr, "Unknown option: %s\n%s", argv[argi], REA_USAGE);
            REA_RETURN(vmExitWithCleanup(EXIT_FAILURE));
        }
        argi++;
    }

    if (dump_ext_builtins) {
        registerExtendedBuiltins();
        extBuiltinDumpInventory(stdout);
        REA_RETURN(vmExitWithCleanup(EXIT_SUCCESS));
    }

    if (prune_cache) {
        REA_RETURN(vmExitWithCleanup(pruneBytecodeCache(stdout, verbose_flag)));
    }

    if (argc <= argi) {
        fprintf(stderr, "%s", REA_USAGE);
        REA_RETURN(vmExitWithCleanup(EXIT_FAILURE));
    }

    const char *path = argv[argi++];
    if (bundle_out && !bundle_flag) {
        fprintf(stderr, "Error: -o names the output of --bundle or --build.\n");
        REA_RETURN(vmExitWithCleanup(EXIT_FAILURE));
    }
    if (bundle_flag) {
        if (!pscalBundleTrailingArgs(PSCAL_FRONTEND_USAGE_NAME, argc, argv, argi, &bundle_out)) {
            REA_RETURN(vmExitWithCleanup(EXIT_FAILURE));
        }
        argi = argc;
        if (!bundle_out) {
            bundle_default_out = pscalBundleDefaultOutput(path);
            bundle_out = bundle_default_out;
        }
    }
    bool bundle_written = false;
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror("open");
        REA_RETURN(vmExitWithCleanup(EXIT_FAILURE));
    }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    rewind(f);
    char *src = (char *)malloc(len + 1);
    if (!src) {
        fclose(f);
        REA_RETURN(vmExitWithCleanup(EXIT_FAILURE));
    }
    size_t bytes_read = fread(src, 1, len, f);
    fclose(f);
    if (bytes_read != (size_t)len) {
        free(src);
        fprintf(stderr, "Error reading source file '%s'\n", path);
        REA_RETURN(vmExitWithCleanup(EXIT_FAILURE));
    }
    src[len] = '\0';

    const char *defines[1] = {NULL};
    int define_count = 0;
#ifdef SDL
    defines[define_count++] = "SDL_ENABLED";
#endif
    char *preprocessed_source = preprocessConditionals(src, defines, define_count);
    const char *effective_src = preprocessed_source ? preprocessed_source : src;

    reaFrontendSetVerboseCompatibilityDiagnostics(
        frontendGetKind() == FRONTEND_KIND_AETHER ? verbose_compat : 0);

#ifdef PSCAL_FRONTEND_HAS_REWRITE_DUMP
    if (dump_rewrite) {
        char *rewritten = reaFrontendRewriteSource(effective_src, path);
        if (!rewritten) {
            if (preprocessed_source) free(preprocessed_source);
            free(src);
            REA_RETURN(vmExitWithCleanup(EXIT_FAILURE));
        }
        fputs(rewritten, stdout);
        if (rewritten[0] != '\0' && rewritten[strlen(rewritten) - 1] != '\n') {
            fputc('\n', stdout);
        }
        free(rewritten);
        if (preprocessed_source) free(preprocessed_source);
        free(src);
        REA_RETURN(vmExitWithCleanup(EXIT_SUCCESS));
    }
#endif
    // Note: Bootstrap of entrypoint is disabled; rely on source top-level or
    // future bytecode-level CALL injection.

    initSymbolSystem();
    reaSymbolStateActive = true;
    /* Rea uses friendly auto-spacing between write() arguments. Aether does NOT:
     * a write/writeln must emit its arguments verbatim so the programmer controls
     * spacing exactly (no "magic" spaces that can't be removed). Aether lowers to
     * Rea, so suppress the spacing specifically for the Aether frontend. */
    gSuppressWriteSpacing = (frontendGetKind() == FRONTEND_KIND_AETHER) ? 1 : 0;
    gUppercaseBooleans = 0;
    reaRegisterFrontendBuiltins();

    if (explore_out) {
        if (!pscalExploreOpen(explore_out, PSCAL_FRONTEND_USAGE_NAME, path, effective_src)) {
            if (preprocessed_source) free(preprocessed_source);
            free(src);
            REA_RETURN(vmExitWithCleanup(EXIT_FAILURE));
        }
        exploreTokens(effective_src);
    }

    DiagnosticCapture diagCapture = {
        .enabled = diagnostics_json,
        .saved_stderr_fd = -1,
        .tmp = NULL
    };
    if (diagnostics_toon) {
        diagCapture.enabled = 1;
    }
    if (!diagnosticCaptureBegin(&diagCapture)) {
        fprintf(stderr, "Warning: failed to initialize diagnostics capture (%s); continuing without structured diagnostics.\n", strerror(errno));
        diagCapture.enabled = 0;
    }

    if (strict_mode) reaFrontendSetStrictMode(1);
    reaFrontendSemanticSetSourcePath(path);
    AST *program = reaFrontendParseSource(effective_src);
    if (!program) {
        diagnosticCaptureEnd(&diagCapture);
        if (diagCapture.enabled) {
            char *diagText = diagnosticCaptureRead(&diagCapture);
            emitDiagnosticsFromText(stderr, diagText, diagnostics_toon);
            free(diagText);
        }
        diagnosticCaptureDispose(&diagCapture);
        if (preprocessed_source) free(preprocessed_source);
        free(src);
        REA_RETURN(vmExitWithCleanup(EXIT_FAILURE));
    }
    pscalExploreTree("parsed", program);
    reaFrontendPerformSemanticAnalysis(program);
    if (pascal_semantic_error_count > 0) pscalExploreTree("checked", program);
    if (pascal_semantic_error_count > 0 && !dump_ast_json) {
        diagnosticCaptureEnd(&diagCapture);
        if (diagCapture.enabled) {
            char *diagText = diagnosticCaptureRead(&diagCapture);
            emitDiagnosticsFromText(stderr, diagText, diagnostics_toon);
            free(diagText);
        }
        diagnosticCaptureDispose(&diagCapture);
        freeAST(program);
        if (preprocessed_source) free(preprocessed_source);
        free(src);
        REA_RETURN(vmExitWithCleanup(EXIT_FAILURE));
    }
    if (dump_ast_json) {
        diagnosticCaptureEnd(&diagCapture);
        diagnosticCaptureDispose(&diagCapture);
        annotateTypes(program, NULL, program);
        dumpASTJSON(program, stdout);
        freeAST(program);
        if (preprocessed_source) free(preprocessed_source);
        free(src);
        REA_RETURN(vmExitWithCleanup(EXIT_SUCCESS));
    }

    List *dep_files = createList();
    collectUsesClauses(program, dep_files);
    /* A module's own imports count too: semantic analysis has loaded them all by now. */
    for (int i = 0; i < reaFrontendGetLoadedModuleCount(); i++) {
        const char *module_path = reaFrontendGetModulePath(i);
        if (module_path) listAppend(dep_files, module_path);
    }
    int dep_count = listSize(dep_files);
    const char **dep_array = NULL;
    if (dep_count > 0) {
        dep_array = malloc(sizeof(char*) * dep_count);
        for (int i = 0; i < dep_count; i++) dep_array[i] = listGet(dep_files, i);
    }

    BytecodeChunk chunk;
    initBytecodeChunk(&chunk);
    setBytecodeChunkSourcePath(&chunk, path);
    bool used_cache = 0;
    const char* cache_miss_reason = NULL;  // else pscalCacheLastLoadError()
    /* A bundle takes the pre-link chunk a compile produces; a cached one comes back linked. */
    if (!no_cache && !bundle_out) used_cache = loadBytecodeFromCache(path, kReaCompilerId, argv[0], dep_array, dep_count, &chunk);
    if (used_cache) {
#if defined(__APPLE__)
#define PSCAL_STAT_SEC(st) ((st).st_mtimespec.tv_sec)
#else
#define PSCAL_STAT_SEC(st) ((st).st_mtim.tv_sec)
#endif
        char* cache_path = buildCachePath(path, kReaCompilerId);
        struct stat cache_stat;
        if (!cache_path || stat(cache_path, &cache_stat) != 0 ||
            !importsAreFresh(program, PSCAL_STAT_SEC(cache_stat))) {
            if (cache_path) free(cache_path);
            freeBytecodeChunk(&chunk);
            initBytecodeChunk(&chunk);
            used_cache = false;
            cache_miss_reason = "an imported file is newer than the cache entry";
        } else {
            free(cache_path);
        }
#undef PSCAL_STAT_SEC
    }
    /* A cache miss re-initialises the chunk (the loader's failure paths and
     * the stale-import reset above), which drops the source path set before
     * the lookup: a cold run then compiled a chunk with no path, and its
     * run-time errors lost their "file:line:" prefix. */
    if (!used_cache) setBytecodeChunkSourcePath(&chunk, path);
    if (verbose_flag && !no_cache && !used_cache) {
        fprintf(stderr, "Cache miss: %s\n", cache_miss_reason ? cache_miss_reason : pscalCacheLastLoadError());
    }

    InterpretResult result = INTERPRET_COMPILE_ERROR;
    bool interrupted = false;
    bool compilation_ok = true;
    if (!used_cache) {
        int moduleCount = reaFrontendGetLoadedModuleCount();
        for (int i = 0; i < moduleCount && compilation_ok; i++) {
            AST *moduleAST = reaFrontendGetModuleAST(i);
            if (!moduleAST) continue;
            if (frontendIsAether()) compilerSetConstantScope(reaFrontendGetModulePath(i));
            annotateTypes(moduleAST, NULL, moduleAST);
            if (!compileModuleAST(moduleAST, &chunk)) {
                compilation_ok = false;
                fprintf(stderr, "Compilation failed while processing module '%s'.\n",
                        reaFrontendGetModuleName(i)
                            ? reaFrontendGetModuleName(i)
                            : reaFrontendGetModulePath(i));
            }
        }
        if (frontendIsAether()) compilerSetConstantScope(NULL);

        // Annotate types for the entire program prior to compilation so that
        // qualified method calls can be resolved to their class-mangled routines.
        if (compilation_ok) {
            annotateTypes(program, NULL, program);
            pscalExploreTree("checked", program);
            compilerEnableDynamicLocals(1);
            compilation_ok = compileASTToBytecode(program, &chunk);
            compilerEnableDynamicLocals(0);
        }
        if (compilation_ok) {
            finalizeBytecode(&chunk);
            if (!no_cache) saveBytecodeToCacheWithDependencies(path, kReaCompilerId, dep_array, dep_count, &chunk);
            if (bundle_out) {
                bundle_written = pscalBundleWrite(bundle_out, path, &chunk, NULL, 0);
                if (!bundle_written) compilation_ok = false;
            }
            // VM 2.0 Phase 2b (plan §5.7): link AFTER saving to cache, never
            // before -- see compiler.c's compileASTToBytecode() comment.
            // Must also run before the disassembly below.
            char link_err[256];
            if (!pscalLinkGlobalSlots(&chunk, link_err, sizeof(link_err))) {
                fprintf(stderr, "Compiler error: failed to link global slots: %s\n", link_err);
                compilation_ok = false;
            }
        }
        if (compilation_ok) {
            if (verbose_flag) {
                fprintf(stderr, "Compilation successful. Bytecode size: %d bytes, Constants: %d\n",
                        chunk.count, chunk.constants_count);
            }
            if (dump_bytecode_flag) {
                fprintf(stderr, "--- Compiling Main Program AST to Bytecode ---\n");
                const char* disasm_name = path ? bytecodeDisplayNameForPath(path) : "CompiledChunk";
                disassembleBytecodeChunk(&chunk, disasm_name, procedure_table);
                if (dump_bytecode_only_flag) {
                    _exit(EXIT_SUCCESS);
                } else if (!no_run_flag) {
                    fprintf(stderr, "\n--- executing Program with VM ---\n");
                }
            }
        } else {
            fprintf(stderr, "Compilation failed with errors.\n");
        }
    } else {
        if (verbose_flag) {
            fprintf(stderr, "Loaded cached bytecode. Bytecode size: %d bytes, Constants: %d\n",
                    chunk.count, chunk.constants_count);
        }
        if (dump_bytecode_flag) {
            const char* disasm_name = path ? bytecodeDisplayNameForPath(path) : "CompiledChunk";
            disassembleBytecodeChunk(&chunk, disasm_name, procedure_table);
            if (dump_bytecode_only_flag) {
                _exit(EXIT_SUCCESS);
            } else if (!no_run_flag) {
                fprintf(stderr, "\n--- executing Program with VM (cached) ---\n");
            }
        }
    }
    if (dep_array) free(dep_array);
    freeList(dep_files);

    diagnosticCaptureEnd(&diagCapture);
    if (diagCapture.enabled) {
        char *diagText = diagnosticCaptureRead(&diagCapture);
        if (!compilation_ok) {
            emitDiagnosticsFromText(stderr, diagText, diagnostics_toon);
        } else {
            int warningCount = 0;
            ParsedDiagnostic *warnings = collectWarningsFromText(diagText, &warningCount);
            holdPendingWarnings(warnings, warningCount, diagnostics_toon);
        }
        free(diagText);
    }
    diagnosticCaptureDispose(&diagCapture);

    if (compilation_ok) {
        if (argc > argi) {
            gParamCount = argc - argi;
            gParamValues = &argv[argi];
        }

        if (bundle_written && build_flag) {
            /* --build: the chunk is linked as loading the bundle will link it. */
            char lib[4096 + 64];
            bool built = false;
            if (gPscalOptDisabled) {
                fprintf(stderr, "--build: -O0 is not supported yet; use --bundle\n");
            } else {
                built = vmNativeBuildLibrary(&chunk, procedure_table, verbose_flag != 0, lib, sizeof(lib)) &&
                        pscalBundleAttachNative(bundle_out, lib);
            }
            if (!built) unlink(bundle_out);
            result = built ? INTERPRET_OK : INTERPRET_COMPILE_ERROR;
        } else if (pscalExploreActive()) {
            pscalExploreCode(&chunk, procedure_table);
            result = INTERPRET_OK;
        } else if (dump_bytecode_only_flag || no_run_flag || bundle_written) {
            result = INTERPRET_OK;
        } else {
            DiagnosticCapture runtimeDiagCapture = {
                .enabled = diagnostics_json || diagnostics_toon,
                .saved_stderr_fd = -1,
                .tmp = NULL
            };
            if (runtimeDiagCapture.enabled && !diagnosticCaptureBegin(&runtimeDiagCapture)) {
                fprintf(stderr, "Warning: failed to initialize runtime diagnostics capture (%s); continuing without structured diagnostics.\n", strerror(errno));
                runtimeDiagCapture.enabled = 0;
            }
            if (runtimeDiagCapture.enabled) {
                gPendingRunCapture = &runtimeDiagCapture;
                gPendingRunPath = path;
                gPendingRunToon = diagnostics_toon;
                armPendingFlush();
            }
            reaInstallSigint();
            VM vm;
            initVM(&vm);
            if (vm_trace_head > 0) vm.trace_head_instructions = vm_trace_head;
            // Inline trace toggle via comment directives: trace on/off inside source
            if (!vm_trace_head && ((preprocessed_source && strstr(preprocessed_source, "trace on")) ||
                                    (src && strstr(src, "trace on")))) {
                vm.trace_head_instructions = 16;
            }
            bool step_ready = pscalStepAttach(&vm);
            g_sigint_vm = &vm;
            if (native_flag && !gPscalOptDisabled && vm.trace_head_instructions <= 0) {
                vmNativePrepare(&chunk, procedure_table, verbose_flag != 0);
            }
            result = !step_ready ? INTERPRET_COMPILE_ERROR :
                interpretBytecode(&vm, &chunk, globalSymbols, constGlobalSymbols, procedure_table, 0);
            g_sigint_vm = NULL;
            interrupted = vmRunWasInterrupted(&vm);   // Ctrl-C: 130, and no runtime-error report
            if (interrupted) {
                result = INTERPRET_OK;
            }
            freeVM(&vm);
            gPendingRunCapture = NULL;
            if (runtimeDiagCapture.enabled) {
                diagnosticCaptureEnd(&runtimeDiagCapture);
                char *diagText = diagnosticCaptureRead(&runtimeDiagCapture);
                /* A run that ended normally can still have written to stderr:
                 * a task whose builtin failed on its worker reports it there
                 * while the program carries on. That text was dropped, so
                 * under --diagnostics-json the failure left no trace (a model
                 * tester, 2026-12-01). */
                if (result != INTERPRET_OK || textHasContent(diagText)) {
                    int warningCount = 0;
                    ParsedDiagnostic *warnings = takePendingWarnings(&warningCount);
                    emitRuntimeDiagnosticsFromText(stderr, diagText, path, diagnostics_toon,
                                                   warnings, warningCount);
                }
                free(diagText);
                diagnosticCaptureDispose(&runtimeDiagCapture);
            }
        }
    }
    vmSetHaltHook(NULL);
    flushPendingWarnings();

    freeBytecodeChunk(&chunk);
    freeAST(program);
    freeProcedureTable();
    if (preprocessed_source) free(preprocessed_source);
    free(src);
    free(bundle_default_out);
    REA_RETURN(vmExitWithCleanup(interrupted ? 128 + SIGINT
                                             : (result == INTERPRET_OK ? EXIT_SUCCESS : EXIT_FAILURE)));
}
#undef REA_RETURN

#ifndef PSCAL_NO_CLI_ENTRYPOINTS
int main(int argc, char **argv) {
    PscalBundle bundle;
    int bundled = pscalBundleOpenSelf(PSCAL_FRONTEND_KIND, &bundle);
    if (bundled < 0) return EXIT_FAILURE;
    if (bundled > 0) s_self_bundle = &bundle;
    return PSCAL_FRONTEND_MAIN_NAME(argc, argv);
}
#endif
