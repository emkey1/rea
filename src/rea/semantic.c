#include "rea/semantic.h"
#include "common/name_index.h"
#include "symbol/symbol.h"
#include "core/globals.h"
#include "core/types.h"
#include "core/utils.h"
#include "rea/parser.h"
#include "rea/frontend_hooks.h"
#include "core/diagmap.h"
#include "common/frontend_kind.h"
#include "ast/ast.h"
#include "ast/closure_registry.h"
#include "compiler/compiler.h"
#include "backend_ast/builtin.h"
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <stdarg.h>
#include <limits.h>
#if defined(_WIN32)
#include <direct.h>
#else
#include <unistd.h>
#endif
#include "common/path_virtualization.h"

/* Module parsing goes through reaFrontendParseSource() (see rea/frontend_hooks.h). */

// Forward declaration from core/utils.c
// Needed to evaluate class constant expressions at compile time
Value evaluateCompileTimeValue(AST *node);

/* ------------------------------------------------------------------------- */
/*  Internal helpers                                                         */
/* ------------------------------------------------------------------------- */

typedef struct ClassInfo {
    char *name;               /* Class name */
    char *parent_name;        /* Parent class name (if any) */
    struct ClassInfo *parent; /* Resolved parent pointer */
    HashTable *fields;        /* Field symbol table */
    HashTable *methods;       /* Method symbol table */
    int line;                 /* Of its declaration */
    const char *path;         /* The file of the module it stands in, NULL for the program's own */
    int ancestors;            /* Classes above it; see checkAncestors */
    int vtable_slot_count;    /* Virtual slots this class occupies, inherited included */
    bool vtable_slots_assigned; /* Layout is computed once per class; see assignClassVTableSlots */
} ClassInfo;

static PSCAL_THREAD_LOCAL HashTable *class_table = NULL;    /* Maps class name -> ClassInfo */
static PSCAL_THREAD_LOCAL AST *gProgramRoot = NULL;         /* Needed for declaration lookups */

typedef enum {
    REA_MODULE_EXPORT_CONST,
    REA_MODULE_EXPORT_VAR,
    REA_MODULE_EXPORT_FUNCTION,
    REA_MODULE_EXPORT_PROCEDURE,
    REA_MODULE_EXPORT_TYPE
} ReaModuleExportKind;

typedef struct ReaModuleExport {
    char *name;                /* Unqualified export name */
    ReaModuleExportKind kind;  /* Export category */
    AST *decl;                 /* Pointer to declaration node inside module AST */
} ReaModuleExport;

typedef struct ReaModuleInfo {
    char *path;                /* Source path (as imported) */
    char *directory;           /* Directory containing the source */
    char *name;                /* Declared module name */
    AST *ast;                  /* Parsed AST root (PROGRAM) */
    AST *module_node;          /* Pointer to AST_MODULE node */
    ReaModuleExport *exports;  /* Dynamic array of exports */
    int export_count;
    int export_capacity;
    bool processed;            /* Semantic analysis applied */
    bool in_progress;          /* Guards against cyclic imports */
} ReaModuleInfo;

typedef struct ReaModuleBinding {
    char *alias;               /* Accessible name within current scope */
    ReaModuleInfo *module;     /* Target module */
    bool allow_unqualified_exports;
} ReaModuleBinding;

typedef struct ReaModuleBindingList {
    ReaModuleBinding *items;
    int count;
    int capacity;
} ReaModuleBindingList;

static PSCAL_THREAD_LOCAL ReaModuleInfo **gLoadedModules = NULL;
static PSCAL_THREAD_LOCAL int gLoadedModuleCount = 0;
static PSCAL_THREAD_LOCAL int gLoadedModuleCapacity = 0;
static PSCAL_THREAD_LOCAL char **gFailedModulePaths = NULL;
static PSCAL_THREAD_LOCAL int gFailedModulePathCount = 0;
static PSCAL_THREAD_LOCAL int gFailedModulePathCapacity = 0;

static void clearFailedModulePaths(void) {
    if (gFailedModulePaths) {
        for (int i = 0; i < gFailedModulePathCount; i++) {
            free(gFailedModulePaths[i]);
        }
        free(gFailedModulePaths);
    }
    gFailedModulePaths = NULL;
    gFailedModulePathCount = 0;
    gFailedModulePathCapacity = 0;
}

static bool noteFailedModulePathOnce(const char *path) {
    char **resized;
    int newCap;

    if (!path || !*path) {
        return true;
    }
    for (int i = 0; i < gFailedModulePathCount; i++) {
        if (gFailedModulePaths[i] && strcasecmp(gFailedModulePaths[i], path) == 0) {
            return false;
        }
    }
    if (gFailedModulePathCount >= gFailedModulePathCapacity) {
        newCap = gFailedModulePathCapacity ? gFailedModulePathCapacity * 2 : 8;
        resized = (char **)realloc(gFailedModulePaths, (size_t)newCap * sizeof(char *));
        if (!resized) {
            fprintf(stderr, "Memory allocation failure expanding failed-module registry.\n");
            EXIT_FAILURE_HANDLER();
        }
        gFailedModulePaths = resized;
        gFailedModulePathCapacity = newCap;
    }
    gFailedModulePaths[gFailedModulePathCount] = strdup(path);
    if (!gFailedModulePaths[gFailedModulePathCount]) {
        fprintf(stderr, "Memory allocation failure recording failed module path.\n");
        EXIT_FAILURE_HANDLER();
    }
    gFailedModulePathCount++;
    return true;
}

static void freeModuleInfo(ReaModuleInfo *info) {
    if (!info) return;
    free(info->path);
    free(info->directory);
    free(info->name);
    if (info->exports) {
        for (int i = 0; i < info->export_count; i++) {
            free(info->exports[i].name);
        }
        free(info->exports);
    }
    if (info->ast) {
        freeAST(info->ast);
    }
    free(info);
}

static void clearModuleCache(void) {
    if (gLoadedModules) {
        for (int i = 0; i < gLoadedModuleCount; i++) {
            freeModuleInfo(gLoadedModules[i]);
        }
        free(gLoadedModules);
    }
    gLoadedModules = NULL;
    gLoadedModuleCount = 0;
    gLoadedModuleCapacity = 0;
    clearFailedModulePaths();
}

static PSCAL_THREAD_LOCAL ReaModuleBindingList *gActiveBindings = NULL;
static PSCAL_THREAD_LOCAL char *gReaSourcePath = NULL;
static PSCAL_THREAD_LOCAL char **gModuleDirStack = NULL;
static PSCAL_THREAD_LOCAL int gModuleDirDepth = 0;
static PSCAL_THREAD_LOCAL int gModuleDirCapacity = 0;
/* Aether: the `use` targets that were not found (D82), for the SCOPE-001 hint
 * on a name one of them would have defined. */
#define REA_MAX_MISSING_IMPORTS 8
static PSCAL_THREAD_LOCAL char *gMissingImports[REA_MAX_MISSING_IMPORTS];
static PSCAL_THREAD_LOCAL bool gMissingImportBroken[REA_MAX_MISSING_IMPORTS];
static PSCAL_THREAD_LOCAL int gMissingImportCount = 0;
/* Why the last loadModuleRecursive() returned NULL: its file was missing, or
 * it was found and did not compile (Aether words the two apart). */
static PSCAL_THREAD_LOCAL bool gModuleLoadBroken = false;

/* Rea: a module could not be had. The error is printed, and the rest would only be about what is missing. */
static PSCAL_THREAD_LOCAL bool gModuleMissing = false;
/* The `use` being resolved: its line, and the module file it is written in
 * (NULL while the program's own file is read). Aether's import diagnostics
 * name that file. */
static PSCAL_THREAD_LOCAL int gImportLine = 0;
static PSCAL_THREAD_LOCAL const char *gImportingModulePath = NULL;
static char *reaDupString(const char *s);
static char *duplicateDirName(const char *path);
static char *tryResolveFromRepository(const char *relative, bool *out_exists);
static char *tryResolveRepoLibFromBase(const char *baseDir, const char *relative, bool *out_exists);
static char *joinPaths(const char *base, const char *relative);

/* `K@3` is a constant of an inner block: see settleNames(). */
static void dropBlockNumbers(char *text) {
    for (char *mark; (mark = strstr(text, ".@")) != NULL;) {
        char *from = mark;
        while (from > text && (isalnum((unsigned char)from[-1]) || from[-1] == '_')) from--;
        memmove(from, mark + 2, strlen(mark + 2) + 1);
    }
    char *to = text;
    for (const char *from = text; *from;) {
        if (*from == '@' && isdigit((unsigned char)from[1])) {
            for (from++; isdigit((unsigned char)*from);) from++;
        } else {
            // The static member `Shape$count` is `Shape.count` in a program
            bool member = *from == '$' && from > text && (isalnum((unsigned char)from[-1]) || from[-1] == '_') &&
                          (isalpha((unsigned char)from[1]) || from[1] == '_');
            *to++ = member ? '.' : *from;
            from++;
        }
    }
    *to = '\0';
}

static void reportReaLineError(int line, const char *fmt, ...) {
    va_list args;
    int displayLine = line;
    char message[1024];
    const char *code = NULL;

    if (frontendIsAether()) {
        displayLine = aetherMapRewrittenLineToSource(line);
    }

    va_start(args, fmt);
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);

    if (frontendIsAether()) {
        code = reaFrontendInferDiagnosticCode(NULL, message);
    } else {
        dropBlockNumbers(message);
    }

    if (gImportingModulePath) {
        fprintf(stderr, "%s:%d: ", gImportingModulePath, line);
    } else if (gReaSourcePath && *gReaSourcePath) {
        fprintf(stderr, "%s:%d: ", gReaSourcePath, displayLine);
    } else {
        fprintf(stderr, "L%d: ", displayLine);
    }
    if (code) {
        fprintf(stderr, "[%s] ", code);
    }
    fputs(message, stderr);
    fprintf(stderr, "\n");
}

/* "identifier 'x' not in scope.", then the front end's repair hint for that
 * name, if it has one. An empty hint means the front end has already reported
 * this name with a better diagnostic: print nothing (the caller still counts
 * the error, so the compile fails). */
static PSCAL_THREAD_LOCAL int gLastNotInScopeLine = -1;
static PSCAL_THREAD_LOCAL char gLastNotInScopeIdent[16][128];
static PSCAL_THREAD_LOCAL int gLastNotInScopeCount = 0;

/* Whether local `decl` comes after the statement `use` is in, in a block around
 * it. An ancestor without a token has no line, so the lookup took any `let` of
 * the function: `b = b + [i];` in a loop above `let b` compiled, and stopped at
 * run time with "Undefined global variable 'b'" (2026-12-02). Globals are out:
 * a function may read one declared below it. */
static bool isLocalDeclaredAfterUse(const AST *decl, const AST *use) {
    const AST *child = use;
    for (const AST *scope = use ? use->parent : NULL; scope; child = scope, scope = scope->parent) {
        if (child->type == AST_FUNCTION_DECL || child->type == AST_PROCEDURE_DECL) return false;
        if (scope->type != AST_COMPOUND) continue;
#ifdef PSCAL_CHECK_DECL_INDEX
        for (int i = 0; i < scope->child_count; i++) {
            if (decl && scope->children[i] == decl && decl->parent != scope) abort();
        }
#endif
        if (!decl || decl->parent != scope) continue;
        int at = astSlotInParent((AST *)child), declAt = astSlotInParent((AST *)decl);
        if (declAt >= 0) return at >= 0 && declAt > at;
    }
    return false;
}

static AST *getDeclsCompound(AST *node);
static ReaModuleExport *findModuleExport(const ReaModuleInfo *module, const char *name);

/* A loaded module that declares function `name` without exporting it, or NULL.
 * The declaration may already carry its qualified name (`Sales.helper`). */
static const ReaModuleInfo *findModuleWithPrivateFunction(const char *name) {
    if (!name) return NULL;
    for (int i = 0; i < gLoadedModuleCount; i++) {
        const ReaModuleInfo *module = gLoadedModules[i];
        if (!module || module->in_progress || !module->module_node || !module->name) continue;
        if (findModuleExport(module, name)) continue;
        AST *decls = getDeclsCompound(module->module_node);
        for (int j = 0; decls && j < decls->child_count; j++) {
            const AST *decl = decls->children[j];
            if (!decl || !decl->token || !decl->token->value) continue;
            if (decl->type != AST_FUNCTION_DECL && decl->type != AST_PROCEDURE_DECL) continue;
            const char *dot = strrchr(decl->token->value, '.');
            if (strcmp(dot ? dot + 1 : decl->token->value, name) == 0) return module;
        }
    }
    return NULL;
}

static int declarationLine(AST *decl);

/* The variable reference being reported, for a hint about its declaration. */
static PSCAL_THREAD_LOCAL const AST *gNotInScopeUse = NULL;

/* The first local `name` declared under `node`, spelled exactly so. Nested
 * functions have their own locals. */
static AST *findLocalNamed(AST *node, const char *name, const AST *root) {
    if (!node || astNoRoomFor(node)) return NULL;
    if (node != root && (node->type == AST_FUNCTION_DECL || node->type == AST_PROCEDURE_DECL))
        return NULL;
    if (node->type == AST_VAR_DECL) {
        for (int i = 0; i < node->child_count; i++) {
            const AST *v = node->children[i];
            if (v && v->type == AST_VARIABLE && v->token && v->token->value &&
                strcmp(v->token->value, name) == 0)
                return node;
        }
    }
    AST *found = findLocalNamed(astOwnLeft(node), name, root);
    if (!found) found = findLocalNamed(node->right, name, root);
    if (!found) found = findLocalNamed(node->extra, name, root);
    for (int i = 0; !found && i < node->child_count; i++)
        found = findLocalNamed(node->children[i], name, root);
    return found;
}

static AST *findEnclosingFunction(AST *node);

/* Whether `use` is the target of a plain `=`, not of `+=` or the like. */
static bool isPlainAssignTarget(const AST *use) {
    const AST *asg = use ? use->parent : NULL;
    return asg && asg->type == AST_ASSIGN && asg->left == use && asg->token &&
           asg->token->type == TOKEN_ASSIGN;
}

/* Names a plain `=` brought in with no `let` (`line = w + ": " + ...`), by
 * function. A later use of the name is the same mistake, and its own "not in
 * scope" told the model to declare it before an ended loop, against the
 * first message's `let` (a walk-ahead of a model tester's round 558). */
static PSCAL_THREAD_LOCAL const AST *gBareAssignFn[16];
static PSCAL_THREAD_LOCAL char gBareAssignIdent[16][128];
static PSCAL_THREAD_LOCAL int gBareAssignLine[16];
static PSCAL_THREAD_LOCAL int gBareAssignCount = 0;

/* Says why a local of that name is out of reach: declared below the use, or in
 * a block that has ended. False when the function has no such local. */
static bool printLocalScopeHint(int useLine, const char *ident) {
    if (!frontendIsAether() || !gNotInScopeUse || !ident) return false;
    /* `line = w + ": " + ...` with no `let`, after a loop over `line` has
     * ended: "declare it before that block" sent the model to the other
     * loop. A plain `=` is a new name, and the front end's hint writes its
     * `let` (a model tester's round 550). */
    if (isPlainAssignTarget(gNotInScopeUse)) return false;
    AST *fn = gNotInScopeUse->parent;
    while (fn && fn->type != AST_FUNCTION_DECL && fn->type != AST_PROCEDURE_DECL) fn = fn->parent;
    AST *decl = fn ? findLocalNamed(fn, ident, fn) : NULL;
    int line = decl ? aetherMapRewrittenLineToSource(declarationLine(decl)) : 0;
    int use = aetherMapRewrittenLineToSource(useLine);
    if (line <= 0 || line == use) return false; /* a `let` that reads itself is neither */
    if (line > use)
        fprintf(stderr, "hint: '%s' is declared on line %d, after this use: move its `let` above "
                        "this line.\n", ident, line);
    else
        fprintf(stderr, "hint: '%s' is declared on line %d, inside a block or loop that has ended: "
                        "declare it before that block to use it here.\n", ident, line);
    return true;
}

/* The names that Rea's own pass over them has reported as missing, which the checks after it come upon again. */
typedef struct {
    char *name;
    int line;
} MissingName;

static PSCAL_THREAD_LOCAL MissingName *gMissingNames = NULL;
static PSCAL_THREAD_LOCAL int gMissingNameCount = 0;

/* Whether it is reported already, on this line; from now on it is. */
static bool isKnownMissing(int line, const char *name, bool note) {
    for (int i = 0; i < gMissingNameCount; i++) {
        if (gMissingNames[i].line == line && strcasecmp(gMissingNames[i].name, name) == 0) return true;
    }
    if (!note) return false;
    MissingName *names = (MissingName *)realloc(gMissingNames, (size_t)(gMissingNameCount + 1) * sizeof(*names));
    char *copy = strdup(name);
    if (names) gMissingNames = names;
    if (names && copy) gMissingNames[gMissingNameCount++] = (MissingName){copy, line};
    else free(copy);
    return false;
}

static void clearMissingNames(void) {
    while (gMissingNameCount > 0) free(gMissingNames[--gMissingNameCount].name);
    free(gMissingNames);
    gMissingNames = NULL;
}

/* `use` names what isn't declared, or, if `declared` is not 0, only below on that line. */
static void reportMissingName(int line, const char *name, int declared) {
    if (isKnownMissing(line, name, true)) return;
    if (declared > 0) reportReaLineError(line, "identifier '%s' not in scope yet: line %d declares it.", name, declared);
    else reportReaLineError(line, "identifier '%s' not in scope.", name);
    pascal_semantic_error_count++;
}

static void reportReaNotInScope(int line, const char *ident) {
    if (ident && isKnownMissing(line, ident, false)) return;
    /* A qualified call on an unknown name (`Nowhere.f(1)`) visits its receiver
     * twice, and `i = i + 1` names `i` twice, so the same "identifier 'x' not in
     * scope." was printed twice for one line: two records under
     * --diagnostics-json (a model tester, 2026-12-01). One per name and line;
     * the caller still counts each. */
    /* Every name once per line, also when another name came between: a record
     * literal of a type from a module that did not compile named `stops`,
     * `named` and `stops` again (a model tester, 2026-12-04). */
    if (line != gLastNotInScopeLine) {
        gLastNotInScopeLine = line;
        gLastNotInScopeCount = 0;
    }
    for (int i = 0; ident && i < gLastNotInScopeCount; i++) {
        if (strncmp(gLastNotInScopeIdent[i], ident, sizeof(gLastNotInScopeIdent[i])) == 0) return;
    }
    if (gLastNotInScopeCount < 16) {
        snprintf(gLastNotInScopeIdent[gLastNotInScopeCount], sizeof(gLastNotInScopeIdent[0]), "%s",
                 ident ? ident : "");
        gLastNotInScopeCount++;
    }

    const AST *useFn = frontendIsAether() && gNotInScopeUse && ident
                           ? findEnclosingFunction((AST *)gNotInScopeUse)
                           : NULL;
    for (int i = 0; useFn && i < gBareAssignCount; i++) {
        if (gBareAssignFn[i] == useFn && gBareAssignLine[i] < line &&
            strncmp(gBareAssignIdent[i], ident, sizeof(gBareAssignIdent[i])) == 0)
            return; /* the caller still counts it */
    }

    const char *hint = reaFrontendUnknownIdentifierHint(ident);

    if (hint && !*hint) {
        return;
    }
    reportReaLineError(line, "identifier '%s' not in scope.", ident);
    if (useFn && gBareAssignCount < 16 && isPlainAssignTarget(gNotInScopeUse)) {
        gBareAssignFn[gBareAssignCount] = useFn;
        snprintf(gBareAssignIdent[gBareAssignCount], sizeof(gBareAssignIdent[0]), "%s", ident);
        gBareAssignLine[gBareAssignCount] = line;
        gBareAssignCount++;
    }
    const ReaModuleInfo *owner =
        !hint && frontendIsAether() ? findModuleWithPrivateFunction(ident) : NULL;
    if (printLocalScopeHint(line, ident)) {
        /* the local's own declaration says the most */
    } else if (hint) {
        fprintf(stderr, "hint: %s\n", hint);
    } else if (owner) {
        /* The qualified call says "not exported"; the bare one had no hint (a
         * model tester, 2026-12-02). */
        fprintf(stderr, "hint: module '%s' has a function '%s' but does not export it: write "
                        "`export fn %s(...)` in the module, or call one of its exports.\n",
                owner->name, ident, ident);
    } else if (frontendIsAether() && gMissingImportCount > 0) {
        /* A name from a module whose `use` was not found: the bare "not in
         * scope" hid that the import itself had failed (D82). */
        if (gMissingImportBroken[0]) {
            fprintf(stderr, "hint: if '%s' comes from module '%s', that module did not compile "
                            "(see its errors above), so none of its names are defined.\n",
                    ident, gMissingImports[0]);
        } else {
            fprintf(stderr, "hint: if '%s' comes from module '%s', that `use` was not found "
                            "(see the IMP-001 warning above), so none of its names are defined.\n",
                    ident, gMissingImports[0]);
        }
    }
}

static void reportReaLineWarning(int line, const char *fmt, ...) {
    va_list args;
    int displayLine = line;
    char message[1024];
    const char *code = NULL;

    if (frontendIsAether()) {
        displayLine = aetherMapRewrittenLineToSource(line);
    }

    va_start(args, fmt);
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);

    if (frontendIsAether()) {
        code = reaFrontendInferDiagnosticCode("compatibility", message);
    }

    if (gImportingModulePath) {
        fprintf(stderr, "%s:%d: warning: ", gImportingModulePath, line);
    } else if (gReaSourcePath && *gReaSourcePath) {
        fprintf(stderr, "%s:%d: warning: ", gReaSourcePath, displayLine);
    } else {
        fprintf(stderr, "L%d: warning: ", displayLine);
    }
    if (code) {
        fprintf(stderr, "[%s] ", code);
    }
    fputs(message, stderr);
    fprintf(stderr, "\n");
}

static PSCAL_THREAD_LOCAL char **gEnvImportPaths = NULL;
static PSCAL_THREAD_LOCAL int gEnvImportPathCount = 0;
static PSCAL_THREAD_LOCAL int gEnvImportPathCapacity = 0;
static PSCAL_THREAD_LOCAL bool gEnvImportPathsLoaded = false;

static void clearEnvImportPaths(void) {
    if (gEnvImportPaths) {
        for (int i = 0; i < gEnvImportPathCount; i++) {
            free(gEnvImportPaths[i]);
        }
        free(gEnvImportPaths);
    }
    gEnvImportPaths = NULL;
    gEnvImportPathCount = 0;
    gEnvImportPathCapacity = 0;
    gEnvImportPathsLoaded = false;
}

#define REA_IMPORT_PATH_ENV "REA_IMPORT_PATH"
#define REA_DEFAULT_IMPORT_DIR "/usr/local/lib/rea"

static PSCAL_THREAD_LOCAL char **gGenericTypeNames = NULL;
static PSCAL_THREAD_LOCAL int gGenericTypeCount = 0;
static PSCAL_THREAD_LOCAL int gGenericTypeCapacity = 0;
static PSCAL_THREAD_LOCAL int *gGenericFrameStack = NULL;
static PSCAL_THREAD_LOCAL int gGenericFrameDepth = 0;
static PSCAL_THREAD_LOCAL int gGenericFrameCapacity = 0;

static bool ensureGenericNameCapacity(int needed) {
    if (gGenericTypeCapacity >= needed) return true;
    int newCap = gGenericTypeCapacity ? gGenericTypeCapacity * 2 : 8;
    while (newCap < needed) newCap *= 2;
    char **resized = (char **)realloc(gGenericTypeNames, (size_t)newCap * sizeof(char *));
    if (!resized) {
        fprintf(stderr, "Memory allocation failure expanding generic type table.\n");
        return false;
    }
    for (int i = gGenericTypeCapacity; i < newCap; i++) {
        resized[i] = NULL;
    }
    gGenericTypeNames = resized;
    gGenericTypeCapacity = newCap;
    return true;
}

static bool ensureGenericFrameCapacity(int needed) {
    if (gGenericFrameCapacity >= needed) return true;
    int newCap = gGenericFrameCapacity ? gGenericFrameCapacity * 2 : 8;
    while (newCap < needed) newCap *= 2;
    int *resized = (int *)realloc(gGenericFrameStack, (size_t)newCap * sizeof(int));
    if (!resized) {
        fprintf(stderr, "Memory allocation failure expanding generic frame stack.\n");
        return false;
    }
    gGenericFrameStack = resized;
    gGenericFrameCapacity = newCap;
    return true;
}

static void pushGenericFrame(void) {
    if (!ensureGenericFrameCapacity(gGenericFrameDepth + 1)) {
        EXIT_FAILURE_HANDLER();
    }
    gGenericFrameStack[gGenericFrameDepth++] = gGenericTypeCount;
}

static void popGenericFrame(void) {
    if (gGenericFrameDepth <= 0) return;
    int start = gGenericFrameStack[--gGenericFrameDepth];
    for (int i = gGenericTypeCount - 1; i >= start; i--) {
        free(gGenericTypeNames[i]);
        gGenericTypeNames[i] = NULL;
    }
    gGenericTypeCount = start;
}

static void addGenericTypeName(const char *name) {
    if (!name) return;
    if (!ensureGenericNameCapacity(gGenericTypeCount + 1)) {
        EXIT_FAILURE_HANDLER();
    }
    gGenericTypeNames[gGenericTypeCount] = strdup(name);
    if (!gGenericTypeNames[gGenericTypeCount]) {
        fprintf(stderr, "Memory allocation failure storing generic type name.\n");
        EXIT_FAILURE_HANDLER();
    }
    gGenericTypeCount++;
}

static bool isGenericTypeName(const char *name) {
    if (!name) return false;
    for (int i = gGenericTypeCount - 1; i >= 0; i--) {
        if (gGenericTypeNames[i] && strcasecmp(gGenericTypeNames[i], name) == 0) {
            return true;
        }
    }
    return false;
}

static void clearGenericTypeState(void) {
    for (int i = 0; i < gGenericTypeCount; i++) {
        free(gGenericTypeNames[i]);
    }
    free(gGenericTypeNames);
    gGenericTypeNames = NULL;
    gGenericTypeCount = 0;
    gGenericTypeCapacity = 0;
    free(gGenericFrameStack);
    gGenericFrameStack = NULL;
    gGenericFrameDepth = 0;
    gGenericFrameCapacity = 0;
}

static void freeDirStack(void) {
    if (!gModuleDirStack) return;
    for (int i = 0; i < gModuleDirDepth; i++) {
        free(gModuleDirStack[i]);
    }
    free(gModuleDirStack);
    gModuleDirStack = NULL;
    gModuleDirDepth = 0;
    gModuleDirCapacity = 0;
}

static bool ensureDirStackCapacity(int needed) {
    if (gModuleDirCapacity >= needed) return true;
    int newCap = gModuleDirCapacity ? gModuleDirCapacity * 2 : 8;
    while (newCap < needed) newCap *= 2;
    char **resized = (char **)realloc(gModuleDirStack, (size_t)newCap * sizeof(char *));
    if (!resized) return false;
    for (int i = gModuleDirCapacity; i < newCap; i++) {
        resized[i] = NULL;
    }
    gModuleDirStack = resized;
    gModuleDirCapacity = newCap;
    return true;
}

static bool pushModuleDir(const char *dir) {
    if (!ensureDirStackCapacity(gModuleDirDepth + 1)) {
        fprintf(stderr, "Memory allocation failure expanding module directory stack.\n");
        return false;
    }
    gModuleDirStack[gModuleDirDepth++] = dir ? reaDupString(dir) : NULL;
    return true;
}

static bool ensureEnvImportPathCapacity(int needed) {
    if (gEnvImportPathCapacity >= needed) {
        return true;
    }
    int newCap = gEnvImportPathCapacity ? gEnvImportPathCapacity * 2 : 4;
    while (newCap < needed) {
        newCap *= 2;
    }
    char **resized = (char **)realloc(gEnvImportPaths, (size_t)newCap * sizeof(char *));
    if (!resized) {
        fprintf(stderr, "Memory allocation failure expanding import search path list.\n");
        return false;
    }
    for (int i = gEnvImportPathCapacity; i < newCap; i++) {
        resized[i] = NULL;
    }
    gEnvImportPaths = resized;
    gEnvImportPathCapacity = newCap;
    return true;
}

static void appendEnvImportPath(const char *path) {
    if (!path || !*path) {
        return;
    }
    if (!ensureEnvImportPathCapacity(gEnvImportPathCount + 1)) {
        EXIT_FAILURE_HANDLER();
    }
    gEnvImportPaths[gEnvImportPathCount] = reaDupString(path);
    gEnvImportPathCount++;
}

static void loadEnvImportPaths(void) {
    if (gEnvImportPathsLoaded) {
        return;
    }
    gEnvImportPathsLoaded = true;

    const char *raw = getenv(REA_IMPORT_PATH_ENV);
    if (!raw || !*raw) {
        return;
    }

    char *cursor = reaDupString(raw);
    if (!cursor) {
        return;
    }

#if defined(_WIN32)
    const char *delims = ";";
#else
    const char *delims = ":;";
#endif

    char *iter = cursor;
    while (*iter) {
        while (*iter == ' ' || *iter == '\t') {
            iter++;
        }
        char *start = iter;
        while (*iter && strchr(delims, *iter) == NULL) {
            iter++;
        }
        char saved = *iter;
        if (*iter) {
            *iter = '\0';
            iter++;
        }

        char *end = start + strlen(start);
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) {
            end--;
        }
        *end = '\0';

        if (*start) {
            appendEnvImportPath(start);
        }

        if (!saved) {
            break;
        }
    }

    free(cursor);
}

static char *tryResolveFromDirectory(const char *dir, const char *relative, bool *out_exists) {
    if (!dir || !*dir || !relative || !*relative) {
        return NULL;
    }
    char *candidate = joinPaths(dir, relative);
    if (!candidate) {
        return NULL;
    }
    FILE *fp = fopen(candidate, "rb");
    if (fp) {
        if (out_exists) {
            *out_exists = true;
        }
        fclose(fp);
        return candidate;
    }
    free(candidate);
    return NULL;
}

static char *tryResolveRepoLibFromBase(const char *baseDir, const char *relative, bool *out_exists) {
    if (!baseDir || !*baseDir || !relative || !*relative) {
        return NULL;
    }

    char *cursor = reaDupString(baseDir);
    if (!cursor) {
        return NULL;
    }

    while (cursor && *cursor) {
        char *libDir = joinPaths(cursor, "lib/rea");
        if (libDir) {
            char *resolved = tryResolveFromDirectory(libDir, relative, out_exists);
            free(libDir);
            if (resolved) {
                free(cursor);
                return resolved;
            }
        }

        char *parent = duplicateDirName(cursor);
        if (!parent) {
            break;
        }
        if (strcmp(parent, cursor) == 0) {
            free(parent);
            break;
        }
        free(cursor);
        cursor = parent;
    }

    free(cursor);
    return NULL;
}

static char *tryResolveFromRepository(const char *relative, bool *out_exists) {
    if (!relative || !*relative) {
        return NULL;
    }

    for (int idx = gModuleDirDepth - 1; idx >= 0; idx--) {
        const char *base = gModuleDirStack ? gModuleDirStack[idx] : NULL;
        char *resolved = tryResolveRepoLibFromBase(base, relative, out_exists);
        if (resolved) {
            return resolved;
        }
    }

#if defined(_WIN32)
    char *cwd = _getcwd(NULL, 0);
#else
    char *cwd = getcwd(NULL, 0);
    if (!cwd) {
#if defined(PATH_MAX)
        char buffer[PATH_MAX];
        if (getcwd(buffer, sizeof(buffer))) {
            cwd = reaDupString(buffer);
        }
#endif
    }
#endif
    if (cwd) {
        char *resolved = tryResolveRepoLibFromBase(cwd, relative, out_exists);
        if (resolved) {
            free(cwd);
            return resolved;
        }
        free(cwd);
    }

    char *resolved = tryResolveRepoLibFromBase(".", relative, out_exists);
    if (resolved) {
        return resolved;
    }

    return NULL;
}

static void popModuleDir(void) {
    if (gModuleDirDepth <= 0) return;
    gModuleDirDepth--;
    free(gModuleDirStack[gModuleDirDepth]);
    gModuleDirStack[gModuleDirDepth] = NULL;
}

static char *reaDupString(const char *s) {
    if (!s) return NULL;
    char *copy = strdup(s);
    if (!copy) {
        fprintf(stderr, "Memory allocation failure duplicating string.\n");
        EXIT_FAILURE_HANDLER();
    }
    return copy;
}

static bool pathIsAbsolute(const char *path) {
    if (!path || !*path) return false;
    if (path[0] == '/' || path[0] == '\\') return true;
#if defined(_WIN32)
    if (isalpha((unsigned char)path[0]) && path[1] == ':') return true;
#endif
    return false;
}

static char *joinPaths(const char *base, const char *relative) {
    if (!relative || !*relative) return base ? reaDupString(base) : NULL;
    if (!base || !*base) return reaDupString(relative);
    size_t base_len = strlen(base);
    bool need_sep = base_len > 0 && base[base_len - 1] != '/' && base[base_len - 1] != '\\';
    size_t rel_len = strlen(relative);
    size_t total = base_len + (need_sep ? 1 : 0) + rel_len + 1;
    char *result = (char *)malloc(total);
    if (!result) {
        fprintf(stderr, "Memory allocation failure joining paths.\n");
        return NULL;
    }
    strcpy(result, base);
    if (need_sep) {
        result[base_len] = '/';
        memcpy(result + base_len + 1, relative, rel_len + 1);
    } else {
        memcpy(result + base_len, relative, rel_len + 1);
    }
    return result;
}

static char *duplicateDirName(const char *path) {
    if (!path) return NULL;
    const char *slash = strrchr(path, '/');
#if defined(_WIN32)
    const char *backslash = strrchr(path, '\\');
    if (!slash || (backslash && backslash > slash)) {
        slash = backslash;
    }
#endif
    if (!slash) {
        return reaDupString(".");
    }
    size_t len = (size_t)(slash - path);
    if (len == 0) len = 1; // Preserve root "" -> "/"
    char *dir = (char *)malloc(len + 1);
    if (!dir) {
        fprintf(stderr, "Memory allocation failure duplicating directory name.\n");
        return NULL;
    }
    memcpy(dir, path, len);
    dir[len] = '\0';
    return dir;
}

void reaSemanticSetSourcePath(const char *path) {
    freeDirStack();
    free(gReaSourcePath);
    gReaSourcePath = path ? reaDupString(path) : NULL;
    if (!path) {
        pushModuleDir(".");
        return;
    }
    char *dir = duplicateDirName(path);
    if (!dir) {
        pushModuleDir(".");
        return;
    }
    pushModuleDir(dir);
    free(dir);
}

const char *reaSemanticGetSourcePath(void) {
    return gReaSourcePath;
}

static void freeBindingList(ReaModuleBindingList *list) {
    if (!list) return;
    for (int i = 0; i < list->count; i++) {
        free(list->items[i].alias);
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->capacity = 0;
}

static bool ensureBindingCapacity(ReaModuleBindingList *list, int needed) {
    if (!list) return false;
    if (list->capacity >= needed) return true;
    int newCap = list->capacity ? list->capacity * 2 : 4;
    while (newCap < needed) newCap *= 2;
    ReaModuleBinding *resized = (ReaModuleBinding *)realloc(list->items, (size_t)newCap * sizeof(ReaModuleBinding));
    if (!resized) {
        fprintf(stderr, "Memory allocation failure expanding module binding list.\n");
        return false;
    }
    list->items = resized;
    list->capacity = newCap;
    return true;
}

static ReaModuleBinding *findBindingInList(const ReaModuleBindingList *list, const char *alias) {
    if (!list || !alias) return NULL;
    for (int i = 0; i < list->count; i++) {
        if (strcasecmp(list->items[i].alias, alias) == 0) {
            return &list->items[i];
        }
    }
    return NULL;
}

static bool addBinding(ReaModuleBindingList *list, const char *alias, ReaModuleInfo *module, int line, bool allow_unqualified_exports) {
    if (!list || !alias || !module) return false;
    ReaModuleBinding *existing = findBindingInList(list, alias);
    if (existing) {
        if (existing->module != module) {
            reportReaLineError(line, "duplicate module alias '%s'.", alias);
            pascal_semantic_error_count++;
            return false;
        }
        if (allow_unqualified_exports) {
            existing->allow_unqualified_exports = true;
        }
        return true; // duplicate binding to same module; ignore
    }
    if (!ensureBindingCapacity(list, list->count + 1)) {
        EXIT_FAILURE_HANDLER();
    }
    list->items[list->count].alias = reaDupString(alias);
    list->items[list->count].module = module;
    list->items[list->count].allow_unqualified_exports = allow_unqualified_exports;
    list->count++;
    return true;
}

static ReaModuleBinding *findActiveBinding(const char *name) {
    if (!gActiveBindings) return NULL;
    return findBindingInList(gActiveBindings, name);
}

static char *tryResolveRelativePath(const char *relative, bool *out_exists) {
    if (!relative || !*relative) return NULL;

    for (int idx = gModuleDirDepth - 1; idx >= 0; idx--) {
        const char *base = gModuleDirStack ? gModuleDirStack[idx] : NULL;
        if (!base) continue;
        char *candidate = joinPaths(base, relative);
        if (!candidate) continue;
        FILE *fp = fopen(candidate, "rb");
        if (fp) {
            if (out_exists) *out_exists = true;
            fclose(fp);
            return candidate;
        }
        free(candidate);
    }

    char *candidate = reaDupString(relative);
    if (!candidate) return NULL;
    FILE *fp = fopen(candidate, "rb");
    if (fp) {
        if (out_exists) *out_exists = true;
        fclose(fp);
        return candidate;
    }
    free(candidate);

    loadEnvImportPaths();
    for (int i = 0; i < gEnvImportPathCount; i++) {
        char *resolved = tryResolveFromDirectory(gEnvImportPaths[i], relative, out_exists);
        if (resolved) {
            return resolved;
        }
    }

    /* Rea's own library (the repository's lib/rea, the one beside the
     * binary and the installed one) is not Aether's: `use "strings";`, from
     * a Go habit, loaded Rea's strings module on a host with Rea installed
     * and reported its Rea syntax as Aether errors (a Go walk, 2026-12-06).
     * Aether's modules are the program's own files. */
    if (frontendIsAether()) return NULL;

    char *repoResolved = tryResolveFromRepository(relative, out_exists);
    if (repoResolved) {
        return repoResolved;
    }

    char besideBinary[PATH_MAX];
    if (pscalLibDirBesideExecutable("rea", besideBinary, sizeof(besideBinary))) {
        char *besideResolved = tryResolveFromDirectory(besideBinary, relative, out_exists);
        if (besideResolved) {
            return besideResolved;
        }
    }

    char *defaultResolved = tryResolveFromDirectory(REA_DEFAULT_IMPORT_DIR, relative, out_exists);
    if (defaultResolved) {
        return defaultResolved;
    }

    return NULL;
}

static char *resolveAlternateSupportPath(const char *path, bool *out_exists) {
    if (!path) return NULL;
    const char *supportMarker = strstr(path, "__support");
    if (!supportMarker) return NULL;
    size_t prefixLen = (size_t)(supportMarker - path);
    if (prefixLen == 0) return NULL;

    const char *suffix = supportMarker;
    char *prefix = (char *)malloc(prefixLen + 1);
    if (!prefix) {
        return NULL;
    }
    memcpy(prefix, path, prefixLen);
    prefix[prefixLen] = '\0';

    while (true) {
        char *underscore = strrchr(prefix, '_');
        if (!underscore) break;
        *underscore = '\0';
        if (*prefix == '\0') break;
        size_t newLen = strlen(prefix) + strlen(suffix) + 1;
        char *candidateRelative = (char *)malloc(newLen);
        if (!candidateRelative) {
            free(prefix);
            return NULL;
        }
        strcpy(candidateRelative, prefix);
        strcat(candidateRelative, suffix);
        char *resolved = tryResolveRelativePath(candidateRelative, out_exists);
        free(candidateRelative);
        if (resolved) {
            free(prefix);
            return resolved;
        }
    }

    free(prefix);
    return NULL;
}

static char *resolveModulePathAsGiven(const char *path, bool *out_exists) {
    if (out_exists) *out_exists = false;
    if (!path || !*path) return NULL;

    if (pathIsAbsolute(path)) {
        FILE *fp = fopen(path, "rb");
        if (fp) {
            if (out_exists) *out_exists = true;
            fclose(fp);
        }
        return reaDupString(path);
    }

    char *resolved = tryResolveRelativePath(path, out_exists);
    if (resolved) {
        return resolved;
    }

    resolved = resolveAlternateSupportPath(path, out_exists);
    if (resolved) {
        return resolved;
    }

    return reaDupString(path);
}

/* True when the last path component has a dot: `use "lib/score_utils.aether"`. */
static bool modulePathHasExtension(const char *path) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    return strchr(base, '.') != NULL;
}

/* Aether's `use "score_utils"` also finds `score_utils.aether`, the name a
 * person or a model gives the file (D82). It used to find only an
 * extensionless file named exactly `score_utils`; the natural name was a
 * missing import, ignored without a word. An extensionless file still wins. */
static char *resolveModulePath(const char *path, bool *out_exists) {
    bool exists = false;
    char *resolved = resolveModulePathAsGiven(path, &exists);
    if (!exists && frontendIsAether() && path && *path && !modulePathHasExtension(path)) {
        size_t len = strlen(path);
        char *withExt = (char *)malloc(len + sizeof(".aether"));
        if (withExt) {
            memcpy(withExt, path, len);
            memcpy(withExt + len, ".aether", sizeof(".aether"));
            bool extExists = false;
            char *extResolved = resolveModulePathAsGiven(withExt, &extExists);
            free(withExt);
            if (extExists) {
                free(resolved);
                resolved = extResolved;
                exists = true;
            } else {
                free(extResolved);
            }
        }
    }
    if (out_exists) *out_exists = exists;
    return resolved;
}

static ReaModuleInfo *findModuleByPath(const char *path) {
    if (!path) return NULL;
    for (int i = 0; i < gLoadedModuleCount; i++) {
        ReaModuleInfo *info = gLoadedModules[i];
        if (!info || !info->path) continue;
        if (strcasecmp(info->path, path) == 0) {
            return info;
        }
    }
    return NULL;
}

/* The functions of a module bear its name, and names don't differ by case. */
static const ReaModuleInfo *findModuleByName(const char *name) {
    for (int i = 0; i < gLoadedModuleCount; i++) {
        if (gLoadedModules[i] && gLoadedModules[i]->name && strcasecmp(gLoadedModules[i]->name, name) == 0) {
            return gLoadedModules[i];
        }
    }
    return NULL;
}

static ReaModuleInfo *appendModuleInfo(void) {
    if (gLoadedModuleCount >= gLoadedModuleCapacity) {
        int newCap = gLoadedModuleCapacity ? gLoadedModuleCapacity * 2 : 4;
        ReaModuleInfo **resized = (ReaModuleInfo **)realloc(gLoadedModules, (size_t)newCap * sizeof(ReaModuleInfo *));
        if (!resized) {
            fprintf(stderr, "Memory allocation failure expanding module registry.\n");
            EXIT_FAILURE_HANDLER();
        }
        for (int i = gLoadedModuleCapacity; i < newCap; i++) {
            resized[i] = NULL;
        }
        gLoadedModules = resized;
        gLoadedModuleCapacity = newCap;
    }
    ReaModuleInfo *info = (ReaModuleInfo *)calloc(1, sizeof(ReaModuleInfo));
    if (!info) {
        fprintf(stderr, "Memory allocation failure creating module record.\n");
        EXIT_FAILURE_HANDLER();
    }
    gLoadedModules[gLoadedModuleCount++] = info;
    return info;
}

static AST *getDeclsCompound(AST *node) {
    if (!node) return NULL;
    AST *block = NULL;
    if (node->type == AST_PROGRAM || node->type == AST_MODULE) {
        block = node->right;
    } else if (node->type == AST_BLOCK) {
        block = node;
    }
    if (!block || block->child_count <= 0 || !block->children) {
        return NULL;
    }
    AST *decls = block->children[0];
    if (decls && decls->type == AST_COMPOUND) {
        return decls;
    }
    return NULL;
}

static AST *findModuleNode(AST *root) {
    if (!root) return NULL;
    if (root->type == AST_MODULE) {
        return root;
    }
    AST *decls = getDeclsCompound(root);
    if (!decls) return NULL;
    for (int i = 0; i < decls->child_count; i++) {
        AST *child = decls->children[i];
        if (child && child->type == AST_MODULE) {
            return child;
        }
    }
    return NULL;
}

static char *readModule(const char *path) {
    char *source = pscalReadTextFile(path, NULL);
    if (!source && !frontendIsAether() && noteFailedModulePathOnce(path)) {
        reportReaLineError(gImportLine, "unable to open module '%s': %s.", path, strerror(errno));
        pascal_semantic_error_count++;
    }
    return source;
}

static bool becomeConstant(AST *node, const AST *decl);
static bool standsIn(const AST *node, const AST *around);

static bool ensureModuleExportCapacity(ReaModuleInfo *module, int needed) {
    if (!module) return false;
    if (module->export_capacity >= needed) return true;
    int newCap = module->export_capacity ? module->export_capacity * 2 : 4;
    while (newCap < needed) newCap *= 2;
    ReaModuleExport *resized = (ReaModuleExport *)realloc(module->exports, (size_t)newCap * sizeof(ReaModuleExport));
    if (!resized) {
        fprintf(stderr, "Memory allocation failure expanding export table for module '%s'.\n", module->name ? module->name : "(unknown)");
        EXIT_FAILURE_HANDLER();
    }
    for (int i = module->export_capacity; i < newCap; i++) {
        memset(&resized[i], 0, sizeof(ReaModuleExport));
    }
    module->exports = resized;
    module->export_capacity = newCap;
    return true;
}

static char *makeQualifiedName(const char *moduleName, const char *member) {
    if (!moduleName || !member) return NULL;
    size_t len = strlen(moduleName) + 1 + strlen(member) + 1;
    char *buf = (char*)malloc(len);
    if (!buf) {
        fprintf(stderr, "Memory allocation failure composing qualified name.\n");
        EXIT_FAILURE_HANDLER();
    }
    snprintf(buf, len, "%s.%s", moduleName, member);
    return buf;
}

static void addModuleExport(ReaModuleInfo *module, const char *name, ReaModuleExportKind kind, AST *decl) {
    if (!module || !name) return;
    if (!ensureModuleExportCapacity(module, module->export_count + 1)) {
        EXIT_FAILURE_HANDLER();
    }
    ReaModuleExport *exp = &module->exports[module->export_count++];
    exp->name = reaDupString(name);
    exp->kind = kind;
    exp->decl = decl;
}

static void collectModuleExports(ReaModuleInfo *module) {
    if (!module || !module->module_node) return;
    AST *decls = getDeclsCompound(module->module_node);
    if (!decls) return;
    for (int i = 0; i < decls->child_count; i++) {
        AST *decl = decls->children[i];
        if (!decl || !decl->is_exported) continue;
        switch (decl->type) {
            case AST_CONST_DECL:
                if (decl->token && decl->token->value) {
                    addModuleExport(module, decl->token->value, REA_MODULE_EXPORT_CONST, decl);
                }
                break;
            case AST_VAR_DECL:
                for (int j = 0; j < decl->child_count; j++) {
                    AST *varNode = decl->children[j];
                    if (!varNode || !varNode->token || !varNode->token->value) continue;
                    addModuleExport(module, varNode->token->value, REA_MODULE_EXPORT_VAR, decl);
                }
                break;
            case AST_FUNCTION_DECL:
                if (decl->token && decl->token->value) {
                    addModuleExport(module, decl->token->value, REA_MODULE_EXPORT_FUNCTION, decl);
                }
                break;
            case AST_PROCEDURE_DECL:
                if (decl->token && decl->token->value) {
                    addModuleExport(module, decl->token->value, REA_MODULE_EXPORT_PROCEDURE, decl);
                }
                break;
            case AST_TYPE_DECL:
                if (decl->token && decl->token->value) {
                    addModuleExport(module, decl->token->value, REA_MODULE_EXPORT_TYPE, decl);
                }
                break;
            default:
                break;
        }
    }
}

static int countFunctionParams(AST *decl) {
    if (!decl) return 0;
    int total = 0;
    for (int i = 0; i < decl->child_count; i++) {
        AST *paramGroup = decl->children[i];
        if (!paramGroup || paramGroup->type != AST_VAR_DECL) continue;
        int groupCount = paramGroup->child_count > 0 ? paramGroup->child_count : 1;
        total += groupCount;
    }
    if (total > 255) {
        total = 255;
    }
    if (total < 0) {
        total = 0;
    }
    return total;
}

static Symbol *ensureModuleProcedureSymbol(ReaModuleInfo *module, AST *decl) {
    if (!module || !module->name || !decl || !decl->token || !decl->token->value) {
        return NULL;
    }

    char *qualified = makeQualifiedName(module->name, decl->token->value);
    if (!qualified) {
        return NULL;
    }

    char lowerName[MAX_SYMBOL_LENGTH];
    strncpy(lowerName, qualified, sizeof(lowerName) - 1);
    lowerName[sizeof(lowerName) - 1] = '\0';
    toLowerString(lowerName);

    Symbol *sym = lookupProcedure(lowerName);
    if (!sym) {
        sym = (Symbol*)calloc(1, sizeof(Symbol));
        if (!sym) {
            fprintf(stderr, "Memory allocation failure registering module procedure '%s'.\n", qualified);
            EXIT_FAILURE_HANDLER();
        }
        sym->name = strdup(lowerName);
        if (!sym->name) {
            fprintf(stderr, "Memory allocation failure duplicating procedure name '%s'.\n", lowerName);
            free(sym);
            EXIT_FAILURE_HANDLER();
        }
        sym->is_alias = false;
        sym->is_const = false;
        sym->is_local_var = false;
        sym->is_inline = false;
        sym->next = NULL;
        sym->real_symbol = NULL;
        sym->enclosing = NULL;
        sym->value = NULL;
        sym->type_def = NULL;
        sym->is_defined = false;
        sym->bytecode_address = 0;
        sym->arity = 0;
        sym->locals_count = 0;
        sym->upvalue_count = 0;
        if (procedure_table) {
            hashTableInsert(procedure_table, sym);
        }
    }

    if (sym) {
        if (sym->type_def) {
            freeAST(sym->type_def);
        }
        sym->type_def = copyAST(decl);
        sym->type = decl ? decl->var_type : TYPE_UNKNOWN;
        sym->is_defined = false;
        sym->arity = (uint8_t)countFunctionParams(decl);
    }

    free(qualified);
    return sym;
}

static void registerProceduresAmong(ReaModuleInfo *module, AST *decls) {
    if (!decls) return;
    for (int i = 0; i < decls->child_count; i++) {
        AST *decl = decls->children[i];
        if (!decl) continue;
        if (decl->type == AST_FUNCTION_DECL || decl->type == AST_PROCEDURE_DECL) {
            ensureModuleProcedureSymbol(module, decl);
        }
    }
}

static void registerModuleInternalProcedures(ReaModuleInfo *module) {
    if (module && module->module_node) registerProceduresAmong(module, getDeclsCompound(module->module_node));
}

static ReaModuleExport *findModuleExport(const ReaModuleInfo *module, const char *name) {
    if (!module || !name) return NULL;
    /* Aether's names are case-sensitive: a module that exports `type Span`
     * and `fn span` gave its importer the type for `span(1, 4)`, "'span' is
     * not callable." (another model's 1.2 probes, 2026-12-06). An exact
     * match comes first; a match in another case stays the fallback. */
    if (frontendIsAether()) {
        for (int i = 0; i < module->export_count; i++) {
            ReaModuleExport *exp = &module->exports[i];
            if (exp->name && strcmp(exp->name, name) == 0) return exp;
        }
    }
    for (int i = 0; i < module->export_count; i++) {
        ReaModuleExport *exp = &module->exports[i];
        if (exp->name && strcasecmp(exp->name, name) == 0) {
            return exp;
        }
    }
    return NULL;
}

/* A bare name that two or more imported modules export: under Aether with a
 * hint that writes it out with each module's name. */
static void reportAmbiguousExport(int line, const char *name) {
    reportReaLineError(line, "ambiguous reference to '%s'.", name);
    if (!frontendIsAether() || !gActiveBindings) return;
    char ways[320];
    size_t used = 0;
    int shown = 0;
    ways[0] = '\0';
    for (int i = 0; i < gActiveBindings->count; i++) {
        const ReaModuleInfo *module = gActiveBindings->items[i].module;
        if (!gActiveBindings->items[i].allow_unqualified_exports || !module || !module->name) continue;
        bool before = false;
        for (int k = 0; k < i && !before; k++) before = gActiveBindings->items[k].module == module;
        if (before || !findModuleExport(module, name)) continue;
        int w = snprintf(ways + used, sizeof(ways) - used, "%s`%s.%s`", shown ? " or " : "", module->name, name);
        if (w < 0 || (size_t)w >= sizeof(ways) - used) break;
        used += (size_t)w;
        shown++;
    }
    if (shown > 1) fprintf(stderr, "hint: more than one module exports it: write %s.\n", ways);
}

/* `Mod.member` names nothing the module exports. Under Aether: file, line and a
 * code (SCOPE-001, through the front end's message table) and the names it
 * does export; the bare "L3: ..." line had none (a model tester, 2026-12-02).
 * A module still loading is part of a `use` cycle, which was reported already
 * as such: its exports are not registered yet, so "not exported" would be
 * false, and nothing more is printed. */
static void reportNotExported(int line, const ReaModuleInfo *module, const char *member) {
    pascal_semantic_error_count++;
    const char *modName = module && module->name ? module->name : "(unknown)";
    if (module && module->in_progress) {
        // Its own code names it: what stands in it is known
        if (gImportingModulePath && module->path && strcmp(module->path, gImportingModulePath) == 0) {
            reportReaLineError(line, "identifier '%s.%s' not in scope.", modName, member);
        }
        return;
    }
    reportReaLineError(line, "'%s' is not exported from module '%s'.", member, modName);
    if (frontendIsAether() && module && module->export_count > 0) {
        char names[256];
        size_t used = 0;
        names[0] = '\0';
        int shown = 0;
        for (int i = 0; i < module->export_count && shown < 8; i++) {
            const char *n = module->exports[i].name;
            if (!n) continue;
            int w = snprintf(names + used, sizeof(names) - used, "%s%s", shown ? ", " : "", n);
            if (w < 0 || (size_t)w >= sizeof(names) - used) break;
            used += (size_t)w;
            shown++;
        }
        fprintf(stderr, "hint: module '%s' exports %s%s; names must match exactly.\n", modName,
                names, module->export_count > shown ? ", ..." : "");
    }
}

static AST *findGlobalFunctionDecl(const char *name) {
    if (!gProgramRoot || !name) return NULL;
    AST *decls = getDeclsCompound(gProgramRoot);
    if (!decls) return NULL;
    for (int i = astNextDeclaring(decls, name, 0); i < decls->child_count; i = astNextDeclaring(decls, name, i + 1)) {
        AST *child = decls->children[i];
        if (!child) continue;
        if ((child->type == AST_FUNCTION_DECL || child->type == AST_PROCEDURE_DECL) &&
            child->token && child->token->value && strcasecmp(child->token->value, name) == 0) {
            return child;
        }
        /* A module's own body is merged into the outer program's AST as an
         * AST_MODULE wrapper, not flattened into these top-level decls, so a
         * plain sibling-to-sibling call within the SAME module (e.g. one
         * function calling another declared later in the same `module { }`
         * block) is otherwise invisible to this scan. That leaves callDecl
         * NULL and falls through to the bare-name procedure_table lookup,
         * which only knows the module-qualified name ("Module.func") and
         * reports a false "identifier not in scope". (Rea's module has given
         * its own calls their full names by now, and nobody else gets them bare.) */
        if (child->type == AST_MODULE && frontendIsAether()) {
            AST *moduleDecls = getDeclsCompound(child);
            if (!moduleDecls) continue;
            for (int j = 0; j < moduleDecls->child_count; j++) {
                AST *mchild = moduleDecls->children[j];
                if (mchild && (mchild->type == AST_FUNCTION_DECL || mchild->type == AST_PROCEDURE_DECL) &&
                    mchild->token && mchild->token->value && strcasecmp(mchild->token->value, name) == 0) {
                    return mchild;
                }
            }
        }
    }
    return NULL;
}

static void collectImportBindings(AST *decls, ReaModuleBindingList *bindings);
static ReaModuleInfo *loadModuleRecursive(const char *path);
static AST *findFunctionInSubtree(AST *node, const char *name);
static AST *ownModuleFunction(const ReaModuleInfo *module, const char *name, const AST *call);
static void registerModuleExports(ReaModuleInfo *module);
static void analyzeProgramWithBindings(AST *root, ReaModuleBindingList *bindings);
static void flattenDeclarationCompounds(AST *node);
static void settleNamesOf(AST *root, ReaModuleBindingList *imports);

static void collectImportBindings(AST *decls, ReaModuleBindingList *bindings) {
    if (!decls || !bindings) return;
    for (int i = 0; i < decls->child_count; i++) {
        AST *child = decls->children[i];
        if (!child || child->type != AST_USES_CLAUSE) continue;
        bool sawExplicitImports = false;
        for (int j = 0; j < child->child_count; j++) {
            AST *importNode = child->children[j];
            if (!importNode || importNode->type != AST_IMPORT || !importNode->token || !importNode->token->value) continue;
            sawExplicitImports = true;
            const char *path = importNode->token->value;
            int line = importNode->token ? importNode->token->line : 0;
            gImportLine = line;
            ReaModuleInfo *mod = loadModuleRecursive(path);
            if (!mod) {
                if (frontendIsAether()) {
                    /* `use "fmt"`: another language's library. The warning
                     * listed where it looked, and every unknown name after it
                     * was asked whether it came from 'fmt', the loop's `i`
                     * included (a model tester's Go series, 2026-12-04). */
                    const char *foreign = gModuleLoadBroken ? NULL : reaFrontendForeignLibraryHint(path);
                    /* Reported by default since D82: shown only under
                     * --verbose-compat, the failed import was invisible, and
                     * its calls failed with a bare SCOPE-001. */
                    if (foreign) {
                        reportReaLineWarning(line, "module '%s' not found: %s", path, foreign);
                    } else if (gModuleLoadBroken) {
                        reportReaLineWarning(line,
                                             "module '%s' was found but did not compile, so its names "
                                             "are not defined: fix the errors reported for its file above.",
                                             path);
                    } else if (modulePathHasExtension(path)) {
                        reportReaLineWarning(line,
                                             "module '%s' not found beside this file, in the working "
                                             "directory or on the import path, so its names are not defined.",
                                             path);
                    } else {
                        reportReaLineWarning(line,
                                             "module '%s' not found: looked for '%s' and '%s.aether' beside "
                                             "this file, in the working directory and on the import path, so "
                                             "its names are not defined.",
                                             path, path, path);
                    }
                    if (!foreign && gMissingImportCount < REA_MAX_MISSING_IMPORTS) {
                        gMissingImportBroken[gMissingImportCount] = gModuleLoadBroken;
                        gMissingImports[gMissingImportCount++] = reaDupString(path);
                    }
                } else {
                    gModuleMissing = true;
                }
                continue;
            }
            const char *alias = NULL;
            if (importNode->left && importNode->left->token && importNode->left->token->value) {
                alias = importNode->left->token->value;
            }
            if (alias && *alias) {
                addBinding(bindings, alias, mod, line, false);
                if (mod->name) {
                    addBinding(bindings, mod->name, mod, line, false);
                }
            } else if (mod->name) {
                addBinding(bindings, mod->name, mod, line, true);
            }
        }
        if (!sawExplicitImports && child->unit_list) {
            for (int j = 0; j < listSize(child->unit_list); j++) {
                const char *path = (const char *)listGet(child->unit_list, j);
                if (!path || !*path) continue;
                ReaModuleInfo *mod = loadModuleRecursive(path);
                if (!mod) {
                    gModuleMissing = !frontendIsAether();
                    continue;
                }
                if (mod->name) {
                    addBinding(bindings, mod->name, mod, 0, true);
                }
            }
        }
    }
}

/* The program that is being compiled, not a module of it. */
static PSCAL_THREAD_LOCAL AST *gMainProgramRoot = NULL;

static AST *topLevelFunction(AST *decls, const char *name) {
    if (!decls || !name) return NULL;
    for (int i = 0; i < decls->child_count; i++) {
        AST *child = decls->children[i];
        if (child && (child->type == AST_FUNCTION_DECL || child->type == AST_PROCEDURE_DECL) &&
            child->token && child->token->value && strcasecmp(child->token->value, name) == 0) {
            return child;
        }
    }
    return NULL;
}

static bool standsIn(const AST *node, const AST *around) {
    while (node && node != around) node = node->parent;
    return node != NULL;
}

/* The module's function for a call in the module itself, which may name what it keeps to itself. */
static AST *ownModuleFunction(const ReaModuleInfo *module, const char *name, const AST *call) {
    if (!module || (!module->in_progress && !standsIn(call, module->module_node))) return NULL;
    // `@help` stands beside the module in its file: see declareOutside()
    return topLevelFunction(getDeclsCompound(name && *name == '@' ? module->ast : module->module_node), name);
}

/* Inside a module a bare call was looked up among the functions of the main
 * program first, so `fn help` in both was "Function 'help' expects 0 arguments,
 * got 1", or a type error of the module's own call. Where both declare the
 * name, the module's calls of it get the module's name (`m.help`), as a call of
 * an imported function does. A nested function of the name keeps the call. */
static bool findNestedFunctionAround(AST *node, const char *name) {
    for (AST *up = node->parent; up; up = up->parent) {
        if (up->type != AST_FUNCTION_DECL && up->type != AST_PROCEDURE_DECL) continue;
        AST *body = up->type == AST_FUNCTION_DECL ? up->extra : up->right;
        AST *found = findFunctionInSubtree(body, name);
        if (found && found != up) return true;
    }
    return false;
}

static void qualifyOwnCalls(AST *node, AST *moduleDecls, const char *moduleName) {
    if (!node || astNoRoomFor(node)) return;
    if (node->type == AST_PROCEDURE_CALL && !node->left && node->token && node->token->value &&
        !strchr(node->token->value, '.') &&
        topLevelFunction(moduleDecls, node->token->value) &&
        topLevelFunction(getDeclsCompound(gMainProgramRoot), node->token->value) &&
        !findNestedFunctionAround(node, node->token->value)) {
        char *qualified = makeQualifiedName(moduleName, node->token->value);
        if (qualified) {
            free(node->token->value);
            node->token->value = qualified;
            node->token->length = strlen(qualified);
        }
    }
    qualifyOwnCalls(astOwnLeft(node), moduleDecls, moduleName);
    if (node->right) qualifyOwnCalls(node->right, moduleDecls, moduleName);
    if (node->extra) qualifyOwnCalls(node->extra, moduleDecls, moduleName);
    for (int i = 0; i < node->child_count; i++) {
        qualifyOwnCalls(node->children[i], moduleDecls, moduleName);
    }
}

/* The module that stands in the program's own file, as in a library's that has a main() to try it: what stands
 * beside it uses it like one that is imported. It is compiled with the program, of whose tree it is a part. */
static ReaModuleInfo *noteOwnModule(AST *program, ReaModuleBindingList *bindings) {
    AST *module = findModuleNode(program);
    if (!module || !module->token || !module->token->value) return NULL;
    const ReaModuleInfo *namesake = findModuleByName(module->token->value);
    if (namesake) {
        reportReaLineError(module->token->line, "module '%s' is declared twice: '%s' has it already.",
                           module->token->value, namesake->path);
        pascal_semantic_error_count++;
        gModuleMissing = true;
        return NULL;
    }
    ReaModuleInfo *info = appendModuleInfo();
    info->name = reaDupString(module->token->value);
    info->module_node = module;
    collectModuleExports(info);
    addBinding(bindings, info->name, info, 0, true);
    return info;
}

/* Modules are compiled in the order of gLoadedModules, and a module enters it
 * before the modules that it uses. A call that stands alone of a method of a
 * module not compiled yet (`lg.say(k);` in a module `bank` that uses `ledger`)
 * was compiled as a call of a value and stopped the program. A module whose
 * imports are done goes last, so that every module stands after those it uses. */
static void moveModuleInfoLast(ReaModuleInfo *info) {
    int at = -1;
    for (int i = 0; i < gLoadedModuleCount; i++) {
        if (gLoadedModules[i] == info) at = i;
    }
    if (at < 0) return;
    for (int i = at; i + 1 < gLoadedModuleCount; i++) {
        gLoadedModules[i] = gLoadedModules[i + 1];
    }
    gLoadedModules[gLoadedModuleCount - 1] = info;
}

static ReaModuleInfo *loadModuleRecursive(const char *path) {
    if (!path) return NULL;

    gModuleLoadBroken = false;
    bool pathExists = false;
    char *resolved = resolveModulePath(path, &pathExists);
    if (!resolved) {
        fprintf(stderr, "Error: unable to resolve module path '%s'.\n", path);
        pascal_semantic_error_count++;
        return NULL;
    }

    ReaModuleInfo *existing = findModuleByPath(resolved);
    if (existing) {
        free(resolved);
        if (existing->in_progress) {
            if (frontendIsAether()) {
                reportReaLineError(gImportLine,
                                   "module '%s' uses itself, directly or through another module: a "
                                   "module cannot `use` a module that uses it.",
                                   path);
            } else {
                reportReaLineError(gImportLine, "Cyclic module dependency detected involving '%s'.",
                                   existing->path ? existing->path : path);
            }
            pascal_semantic_error_count++;
        }
        return existing;
    }

    char *source = readModule(resolved);
    if (!source) {
        free(resolved);
        return NULL;
    }

    int was_parsing_library = reaFrontendIsParsingLibraryFile();
    reaFrontendSetParsingLibraryFile(1);
    const char *previousReportPath = reaFrontendSwapReportPath(resolved);
    char *previousConstants = compilerGetConstantScope() ? reaDupString(compilerGetConstantScope()) : NULL;
    compilerSetConstantScope(resolved);
    AST *ast = reaFrontendParseSource(source);
    reaFrontendSwapReportPath(previousReportPath);
    reaFrontendSetParsingLibraryFile(was_parsing_library);
    if (!ast) {
        compilerSetConstantScope(previousConstants);
        free(previousConstants);
        gModuleLoadBroken = true;
        // Its errors are printed. Aether goes on: what the program needs of the module will be missing.
        if (!frontendIsAether()) pascal_semantic_error_count++;
        free(source);
        free(resolved);
        return NULL;
    }

    if (!verifyASTLinks(ast, NULL)) {
        fprintf(stderr, "AST verification failed while parsing module '%s'.\n", resolved);
        compilerSetConstantScope(previousConstants);
        free(previousConstants);
        pascal_semantic_error_count++;
        gModuleLoadBroken = true;
        freeAST(ast);
        free(source);
        free(resolved);
        return NULL;
    }

    if (!frontendIsAether()) flattenDeclarationCompounds(ast);
    annotateTypes(ast, NULL, ast);

    AST *moduleNode = findModuleNode(ast);
    if (!moduleNode || !moduleNode->token || !moduleNode->token->value) {
        if (frontendIsAether()) {
            fprintf(stderr, "%s:1: [IMP-001] module file '%s' has no `mod Name { ... }` block: a "
                            "module wraps its exports in one.\n", resolved, path);
        } else {
            reportReaLineError(gImportLine, "module file '%s' does not contain a module declaration.", resolved);
        }
        compilerSetConstantScope(previousConstants);
        free(previousConstants);
        pascal_semantic_error_count++;
        gModuleLoadBroken = true;
        freeAST(ast);
        free(source);
        free(resolved);
        return NULL;
    }

    const ReaModuleInfo *namesake = frontendIsAether() ? NULL : findModuleByName(moduleNode->token->value);
    if (namesake) {
        reportReaLineError(gImportLine, "'%s' declares module '%s', which '%s' has already.", resolved,
                           moduleNode->token->value, namesake->path ? namesake->path : "this program");
        compilerSetConstantScope(previousConstants);
        free(previousConstants);
        pascal_semantic_error_count++;
        freeAST(ast);
        free(source);
        free(resolved);
        return NULL;
    }

    ReaModuleInfo *info = appendModuleInfo();
    info->path = resolved;
    info->directory = duplicateDirName(resolved);
    info->name = reaDupString(moduleNode->token->value);
    info->ast = ast;
    info->module_node = moduleNode;
    info->export_count = 0;
    info->processed = false;
    info->in_progress = true;

    AST *decls = getDeclsCompound(moduleNode);
    AST *programDecls = getDeclsCompound(ast);
    ReaModuleBindingList moduleBindings = {0};

    bool pushed_dir = false;
    if (info->directory && pushModuleDir(info->directory)) {
        pushed_dir = true;
    }

    const char *importingModulePath = gImportingModulePath;
    gImportingModulePath = info->path;
    collectImportBindings(programDecls, &moduleBindings);
    collectImportBindings(decls, &moduleBindings);
    gImportingModulePath = importingModulePath;

    collectModuleExports(info);
    if (!frontendIsAether() && !gModuleMissing) {
        // What stands beside the module in its file uses it like an importer
        addBinding(&moduleBindings, info->name, info, 0, true);
        const char *importerPath = reaFrontendSwapReportPath(info->path);
        gImportingModulePath = info->path;
        settleNamesOf(ast, &moduleBindings);
        gImportingModulePath = importingModulePath;
        reaFrontendSwapReportPath(importerPath);
    }

    registerModuleInternalProcedures(info);
    if (frontendIsAether()) qualifyOwnCalls(decls, decls, info->name);
    else registerProceduresAmong(info, programDecls);

    /* Self-binding: a module's own body may call one of its exports through
     * its own qualified name (e.g. `Util.helperOne(x)` from inside `mod Util`),
     * not just the bare unqualified form. moduleFromExpression()/handleModuleCall()
     * resolve a qualified call's receiver via findActiveBinding(), which only
     * knows about modules reached through #import/use -- a module never
     * imports itself, so without this the receiver lookup always missed and
     * the call fell through to the generic receiver.method(args) path,
     * leaving the module name as a bogus extra argument (wrong arity) and an
     * unresolved "identifier not in scope" for the receiver itself. */
    addBinding(&moduleBindings, info->name, info, 0, false);

    /* An error in the module's body named the main program's file, with the
     * module's line ("program.aether:3" for m.aether:3). */
    const char *importerReportPath = reaFrontendSwapReportPath(info->path);
    gImportingModulePath = info->path;
    if (!gModuleMissing) analyzeProgramWithBindings(ast, &moduleBindings);
    gImportingModulePath = importingModulePath;
    reaFrontendSwapReportPath(importerReportPath);
    if (pushed_dir) {
        popModuleDir();
    }

    info->processed = true;
    info->in_progress = false;

    registerModuleExports(info);
    moveModuleInfoLast(info);
    compilerSetConstantScope(previousConstants);
    free(previousConstants);

    freeBindingList(&moduleBindings);
    free(source);
    return info;
}

static void registerModuleExports(ReaModuleInfo *module) {
    if (!module || !module->name) return;
    for (int i = 0; i < module->export_count; i++) {
        ReaModuleExport *exp = &module->exports[i];
        if (!exp->name) continue;
        switch (exp->kind) {
            case REA_MODULE_EXPORT_FUNCTION:
            case REA_MODULE_EXPORT_PROCEDURE: {
                ensureModuleProcedureSymbol(module, exp->decl);
                break;
            }
            case REA_MODULE_EXPORT_CONST: {
                char *qualified = makeQualifiedName(module->name, exp->name);
                if (!qualified) break;
                AST *decl = exp->decl;
                if (decl && decl->left) {
                    Value v = evaluateConstantDeclaration(decl->left, decl->right ? decl->right->var_type : TYPE_UNKNOWN);
                    if (VALUE_TYPE(v) != TYPE_VOID && VALUE_TYPE(v) != TYPE_UNKNOWN) {
                        insertConstGlobalSymbol(qualified, v);
                        addCompilerConstant(qualified, &v, decl->token ? decl->token->line : 0);
                    }
                    freeValue(&v);
                }
                free(qualified);
                break;
            }
            case REA_MODULE_EXPORT_VAR: {
                char *qualified = makeQualifiedName(module->name, exp->name);
                if (!qualified) break;
                AST *decl = exp->decl;
                if (decl) {
                    AST *typeNode = decl->right;
                    VarType vt = decl->var_type;
                    if (vt == TYPE_UNKNOWN && typeNode) {
                        vt = typeNode->var_type;
                    }
                    if (typeNode && typeNode->type == AST_ARRAY_TYPE) vt = TYPE_ARRAY; // the declaration has its elements'
                    insertGlobalSymbol(qualified, vt, typeNode);
                }
                free(qualified);
                break;
            }
            case REA_MODULE_EXPORT_TYPE:
            default:
                break;
        }
    }
}

/* The module whose `member` is meant by `expr.member`. There may be a variable of that name as well, since
 * names don't differ by case: `T.make()` and `t.size()`. The spelling says then which it is, or else the member. */
static ReaModuleInfo *moduleFromExpression(AST *expr, const char *member) {
    if (!expr || expr->type != AST_VARIABLE || !expr->token || !expr->token->value) return NULL;
    const char *name = expr->token->value;
    ReaModuleBinding *binding = findActiveBinding(name);
    if (!binding) return NULL;
    AST *decl = frontendIsAether() ? NULL : findStaticDeclarationInAST(name, expr, gProgramRoot);
    if (decl && (decl->type == AST_VAR_DECL || decl->type == AST_CONST_DECL)) {
        const char *variable = decl->type == AST_CONST_DECL ? decl->token->value : name;
        for (int i = 0; decl->type == AST_VAR_DECL && i < decl->child_count; i++) {
            const AST *var = decl->children[i];
            if (var && var->token && strcasecmp(var->token->value, name) == 0) variable = var->token->value;
        }
        bool asModule = strcmp(binding->alias, name) == 0, asVariable = strcmp(variable, name) == 0;
        if (asModule != asVariable ? asVariable : !findModuleExport(binding->module, member)) return NULL;
    }
    return binding->module;
}

static void convertFieldAccessToVariable(AST *node, const char *qualifiedName, VarType type, AST *typeDef) {
    if (!node || !qualifiedName) return;
    int line = node->token ? node->token->line : 0;
    if (node->left) {
        freeAST(node->left);
        node->left = NULL;
    }
    if (node->right) {
        freeAST(node->right);
        node->right = NULL;
    }
    if (node->extra) {
        freeAST(node->extra);
        node->extra = NULL;
    }
    if (node->token) {
        freeToken(node->token);
        node->token = NULL;
    }
    node->type = AST_VARIABLE;
    node->token = newToken(TOKEN_IDENTIFIER, qualifiedName, line, 0);
    node->var_type = type;
    node->type_def = typeDef ? copyAST(typeDef) : NULL; /* the one before is often a declaration's own, never ours to free */
    node->child_count = 0;
    if (node->children) {
        free(node->children);
        node->children = NULL;
        node->child_capacity = 0;
    }
}

/* `K = 5;` on a const, here or in a module. */
/* Whether the call changes the variable given as its argument `index`, as inc() and val() do. */
static bool callChangesArgument(const AST *call, int index) {
    const char *name = call->token ? call->token->value : NULL;
    char lowered[MAX_SYMBOL_LENGTH];
    if (!name || frontendIsAether() || !isBuiltin(name)) return false;
    snprintf(lowered, sizeof(lowered), "%s", name);
    toLowerString(lowered);
    return !lookupProcedure(lowered) && builtinChangesArgument(name, index, call->child_count, call->children[index]);
}

/* Whether an assignment or a routine changes what `node` names, or an element of it. */
static bool isChanged(const AST *node) {
    const AST *above = node->parent;
    while (above && above->type == AST_ARRAY_ACCESS && above->left == node && !frontendIsAether()) {
        node = above;
        above = node->parent;
    }
    if (above && above->type == AST_ASSIGN) return above->left == node;
    for (int i = 0; above && above->type == AST_PROCEDURE_CALL && i < above->child_count; i++) {
        if (above->children[i] == node) return callChangesArgument(above, i);
    }
    return false;
}

static void reportConstWrite(int line, const char *name, const char *module) {
    pascal_semantic_error_count++;
    reportReaLineError(line, "cannot assign to constant '%s%s%s'.",
                       module ? module : "", module ? "." : "", name);
    if (!frontendIsAether()) return;
    if (module) {
        fprintf(stderr, "hint: copy it into a variable first, `let v = %s.%s;`, and change the copy.\n",
                module, name);
    } else {
        fprintf(stderr, "hint: a `const` never changes: declare it with `let` if it must.\n");
    }
}

/* `Shapes.count` in the module Shapes itself, which may name what it keeps to itself. */
static bool becomeOwnValue(AST *node, const ReaModuleInfo *module, const char *member) {
    if (!module->in_progress && !standsIn(node, module->module_node)) return false;
    char *qualified = makeQualifiedName(module->name, member);
    AST *decls = getDeclsCompound(module->module_node), *found = NULL;
    for (int i = 0; decls && i < decls->child_count && !found; i++) {
        AST *decl = decls->children[i];
        if (decl && decl->type == AST_CONST_DECL && strcasecmp(decl->token->value, qualified) == 0) found = decl;
        for (int j = 0; decl && decl->type == AST_VAR_DECL && j < decl->child_count; j++) {
            if (strcasecmp(decl->children[j]->token->value, qualified) == 0) found = decl;
        }
    }
    if (found && found->type == AST_CONST_DECL && isChanged(node)) {
        reportConstWrite(node->right->token->line, member, module->name);
    } else if (found && !(found->type == AST_CONST_DECL && becomeConstant(node, found))) {
        convertFieldAccessToVariable(node, qualified, found->var_type, found->right);
    }
    free(qualified);
    return found != NULL;
}

static bool handleModuleFieldAccess(AST *node) {
    if (!node || node->type != AST_FIELD_ACCESS) return false;
    const char *member = (node->right && node->right->token) ? node->right->token->value : NULL;
    ReaModuleInfo *module = member ? moduleFromExpression(node->left, member) : NULL;
    if (!module) return false;
    ReaModuleExport *exp = findModuleExport(module, member);
    if (!exp && !frontendIsAether() && becomeOwnValue(node, module, member)) return true;
    if (!exp) {
        reportNotExported(node->token ? node->token->line
                                      : (node->right && node->right->token ? node->right->token->line : 0),
                          module, member);
        return true;
    }

    if (exp->kind == REA_MODULE_EXPORT_CONST && isChanged(node)) {
        reportConstWrite(node->token ? node->token->line
                                     : (node->right && node->right->token ? node->right->token->line : 0),
                         exp->name ? exp->name : member, module->name ? module->name : "(unknown)");
        return true;
    }
    if (exp->kind == REA_MODULE_EXPORT_CONST || exp->kind == REA_MODULE_EXPORT_VAR) {
        char *qualified = makeQualifiedName(module->name, exp->name);
        VarType vt = (exp->kind == REA_MODULE_EXPORT_CONST && exp->decl) ? exp->decl->var_type : TYPE_UNKNOWN;
        AST *typeNode = NULL;
        if (exp->kind == REA_MODULE_EXPORT_VAR && exp->decl) {
            typeNode = exp->decl->right;
            if (typeNode && vt == TYPE_UNKNOWN) vt = typeNode->var_type;
        }
        convertFieldAccessToVariable(node, qualified, vt, typeNode);
        free(qualified);
    } else {
        const char *moduleName = module->name ? module->name : "(unknown)";
        pascal_semantic_error_count++;
        reportReaLineError(node->token ? node->token->line : 0,
                           "member '%s' is not a value exported from module '%s'.", member, moduleName);
        if (frontendIsAether() &&
            (exp->kind == REA_MODULE_EXPORT_FUNCTION || exp->kind == REA_MODULE_EXPORT_PROCEDURE)) {
            fprintf(stderr, "hint: it is a function: call it, `%s.%s(...)`.\n", moduleName, member);
        }
    }
    return true;
}

static void adjustCallChildrenForModule(AST *call) {
    if (!call || call->child_count <= 0 || !call->children) return;
    // Shift arguments left to remove the module expression stored as first child.
    freeAST(call->children[0]);
    for (int i = 1; i < call->child_count; i++) {
        call->children[i - 1] = call->children[i];
    }
    call->child_count--;
    if (call->child_count >= 0) {
        call->children[call->child_count] = NULL;
    }
}

static bool handleModuleCall(AST *node) {
    if (!node || node->type != AST_PROCEDURE_CALL) return false;
    const char *member = node->token ? node->token->value : NULL;
    if (!member && node->right && node->right->token) {
        member = node->right->token->value;
    }
    ReaModuleInfo *module = member ? moduleFromExpression(node->left, member) : NULL;
    if (!module) return false;
    ReaModuleExport *exp = findModuleExport(module, member);
    /* A module may name its own private function in full; it was refused with no
     * message, as the exports of a module still loading are not listed. */
    ReaModuleExport own = {0};
    AST *ownDecl = !exp ? ownModuleFunction(module, member, node) : NULL;
    if (ownDecl) {
        own.name = ownDecl->token->value;
        own.kind = ownDecl->type == AST_FUNCTION_DECL ? REA_MODULE_EXPORT_FUNCTION : REA_MODULE_EXPORT_PROCEDURE;
        own.decl = ownDecl;
        exp = &own;
    }
    if (!exp || (exp->kind != REA_MODULE_EXPORT_FUNCTION && exp->kind != REA_MODULE_EXPORT_PROCEDURE)) {
        if (exp && !frontendIsAether()) {
            reportReaLineError(node->token ? node->token->line : 0, "'%s.%s' is not a function.", module->name, member);
            pascal_semantic_error_count++;
        } else {
            reportNotExported(node->token ? node->token->line : 0, module, member);
        }
        return true;
    }

    char *qualified = makeQualifiedName(module->name, exp->name);
    adjustCallChildrenForModule(node);
    if (node->left) {
        node->left = NULL;
    }
    int line = node->token ? node->token->line : 0;
    if (node->token) {
        freeToken(node->token);
    }
    node->token = newToken(TOKEN_IDENTIFIER, qualified, line, 0);
    node->var_type = (exp->kind == REA_MODULE_EXPORT_FUNCTION && exp->decl) ? exp->decl->var_type : TYPE_VOID;
    node->type_def = NULL;
    if (exp->kind == REA_MODULE_EXPORT_FUNCTION && exp->decl) {
        node->type_def = exp->decl->right ? copyAST(exp->decl->right) : NULL;
    }
    node->i_val = 0;
    free(qualified);
    return true;
}

static int countAccessibleExports(const char *name, ReaModuleBindingList *bindings, ReaModuleInfo **firstModule, ReaModuleExport **firstExport) {
    if (firstModule) *firstModule = NULL;
    if (firstExport) *firstExport = NULL;
    if (!bindings || !name) return 0;
    int count = 0;
    ReaModuleInfo **seen = NULL;
    int seenCount = 0;
    for (int i = 0; i < bindings->count; i++) {
        if (!bindings->items[i].allow_unqualified_exports) {
            continue;
        }
        ReaModuleInfo *module = bindings->items[i].module;
        if (!module) continue;
        bool alreadySeen = false;
        for (int s = 0; s < seenCount; s++) {
            if (seen[s] == module) {
                alreadySeen = true;
                break;
            }
        }
        if (alreadySeen) continue;
        ReaModuleExport *exp = findModuleExport(module, name);
        if (exp) {
            if (count == 0) {
                if (firstModule) *firstModule = module;
                if (firstExport) *firstExport = exp;
            }
            count++;
        }
        seen = (ReaModuleInfo **)realloc(seen, (size_t)(seenCount + 1) * sizeof(ReaModuleInfo *));
        if (!seen) {
            fprintf(stderr, "Memory allocation failure tracking module export lookups.\n");
            EXIT_FAILURE_HANDLER();
        }
        seen[seenCount++] = module;
    }
    free(seen);
    return count;
}

static PSCAL_THREAD_LOCAL int gMatchTempCounter = 0;

static AST *cloneTypeForVar(VarType type, AST *typeDef, int line) {
    if (typeDef) {
        return copyAST(typeDef);
    }
    const char *name = NULL;
    switch (type) {
        case TYPE_INT64: name = "int"; break;
        case TYPE_INT32: name = "int32"; break;
        case TYPE_INT16: name = "int16"; break;
        case TYPE_INT8:  name = "int8"; break;
        case TYPE_UINT64: name = "uint64"; break;
        case TYPE_UINT32: name = "uint32"; break;
        case TYPE_UINT16: name = "uint16"; break;
        case TYPE_UINT8:  name = "uint8"; break;
        case TYPE_DOUBLE:
        case TYPE_LONG_DOUBLE:
            name = "float";
            break;
        case TYPE_FLOAT: name = "float32"; break;
        case TYPE_BOOLEAN: name = "bool"; break;
        case TYPE_STRING:
        case TYPE_UNICODE_STRING:
            name = "str";
            break;
        case TYPE_CHAR:   name = "char"; break;
        case TYPE_BYTE:   name = "byte"; break;
        default:
            break;
    }
    if (name) {
        Token *tok = newToken(TOKEN_IDENTIFIER, name, line, 0);
        AST *typeNode = newASTNode(AST_TYPE_IDENTIFIER, tok);
        setTypeAST(typeNode, type);
        return typeNode;
    }
    if (type == TYPE_POINTER) {
        AST *ptrNode = newASTNode(AST_POINTER_TYPE, NULL);
        setTypeAST(ptrNode, TYPE_POINTER);
        Token *tok = newToken(TOKEN_IDENTIFIER, "byte", line, 0);
        AST *base = newASTNode(AST_TYPE_IDENTIFIER, tok);
        setTypeAST(base, TYPE_BYTE);
        setRight(ptrNode, base);
        return ptrNode;
    }
    return NULL;
}

static AST *createBooleanLiteral(bool value, int line) {
    Token *tok = newToken(value ? TOKEN_TRUE : TOKEN_FALSE, value ? "true" : "false", line, 0);
    AST *node = newASTNode(AST_BOOLEAN, tok);
    node->i_val = value ? 1 : 0;
    setTypeAST(node, TYPE_BOOLEAN);
    return node;
}

static AST *createVarRef(const char *name, VarType type, AST *typeDef, int line) {
    Token *tok = newToken(TOKEN_IDENTIFIER, name, line, 0);
    AST *var = newASTNode(AST_VARIABLE, tok);
    setTypeAST(var, type);
    if (typeDef) {
        var->type_def = copyAST(typeDef);
    }
    return var;
}

static AST *createAssignment(AST *lhs, AST *rhs, int line) {
    Token *tok = newToken(TOKEN_ASSIGN, ":=", line, 0);
    AST *assign = newASTNode(AST_ASSIGN, tok);
    setLeft(assign, lhs);
    setRight(assign, rhs);
    setTypeAST(assign, lhs ? lhs->var_type : TYPE_VOID);
    return assign;
}

static bool isDeclarationCompound(AST *node);

/* ------------------------------------------------------------------------- */
/*  Rea: what `match` becomes                                                */
/* ------------------------------------------------------------------------- */

static int lineOfTree(AST *node) {
    if (!node || astNoRoomFor(node)) return 0;
    if (node->token && node->token->line > 0) return node->token->line;
    int line = lineOfTree(astOwnLeft(node));
    if (!line) line = lineOfTree(node->right);
    for (int i = 0; !line && i < node->child_count; i++) line = lineOfTree(node->children[i]);
    return line;
}

/* `int name = value;`, whose type is still to come when `type` is NULL (settleMatchVariable). */
static AST *createVariable(const char *name, AST *type, AST *value, int line) {
    AST *var = newASTNode(AST_VARIABLE, newToken(TOKEN_IDENTIFIER, name, line, 0));
    AST *decl = newASTNode(AST_VAR_DECL, NULL);
    addChild(decl, var);
    setRight(decl, type);
    setLeft(decl, value);
    setTypeAST(var, type ? type->var_type : TYPE_UNKNOWN);
    setTypeAST(decl, var->var_type);
    return decl;
}

static AST *createIf(AST *condition, AST *then) {
    AST *node = newASTNode(AST_IF, NULL);
    setLeft(node, condition);
    setRight(node, then);
    return node;
}

/* The value of a `match` goes into a variable of its own, and each case becomes an `if` that runs as
 * long as none before it has taken the value:
 *
 *     { value = ...; taken = false;
 *       if (!taken) { if (value == 3) { taken = true; { ... } } }
 *       if (!taken) { n = value; if (n > 7) { taken = true; { ... } } }
 *       if (!taken) { ... } }
 *
 * The node itself becomes this block. */
static void expandMatch(AST *match) {
    AST *value = match->left, *otherwise = match->extra, **cases = match->children;
    int count = match->child_count, line = match->token ? match->token->line : lineOfTree(value);
    if (match->token) {
        freeToken(match->token);
        match->token = NULL;
    }
    match->type = AST_COMPOUND;
    match->left = match->extra = NULL;
    match->children = NULL;
    match->child_count = match->child_capacity = 0;

    char valueName[64], takenName[64];
    snprintf(valueName, sizeof(valueName), "__rea_match_val_%d", gMatchTempCounter);
    snprintf(takenName, sizeof(takenName), "__rea_match_taken_%d", gMatchTempCounter);
    gMatchTempCounter++;
    addChild(match, createVariable(valueName, NULL, value, line));
    addChild(match, createVariable(takenName, cloneTypeForVar(TYPE_BOOLEAN, NULL, line),
                                   createBooleanLiteral(false, line), line));

    for (int i = 0; i <= count; i++) {
        AST *branch = i < count ? cases[i] : NULL;
        AST *pattern = branch ? branch->left : NULL, *guard = branch ? branch->extra : NULL;
        AST *run = branch ? branch->right : otherwise;
        if (branch) {
            branch->left = branch->right = branch->extra = NULL;
            freeAST(branch);
        }
        if (!run) continue;
        int at = pattern && lineOfTree(pattern) ? lineOfTree(pattern) : line;
        if (branch) {
            AST *body = newASTNode(AST_COMPOUND, NULL);
            addChild(body, createAssignment(createVarRef(takenName, TYPE_BOOLEAN, NULL, at),
                                            createBooleanLiteral(true, at), at));
            addChild(body, run);
            run = guard ? createIf(guard, body) : body;
        }
        if (pattern && pattern->type == AST_PATTERN_BINDING) {
            AST *block = newASTNode(AST_COMPOUND, NULL);
            addChild(block, createVariable(pattern->token->value, NULL,
                                           createVarRef(valueName, TYPE_UNKNOWN, NULL, at), at));
            addChild(block, run);
            freeAST(pattern);
            run = block;
        } else if (pattern) {
            AST *same = newASTNode(AST_BINARY_OP, newToken(TOKEN_EQUAL, "=", at, 0));
            setLeft(same, createVarRef(valueName, TYPE_UNKNOWN, NULL, at));
            setRight(same, pattern);
            setTypeAST(same, TYPE_BOOLEAN);
            run = createIf(same, run);
        }
        AST *notTaken = newASTNode(AST_UNARY_OP, newToken(TOKEN_NOT, "not", at, 0));
        setLeft(notTaken, createVarRef(takenName, TYPE_BOOLEAN, NULL, at));
        setTypeAST(notTaken, TYPE_BOOLEAN);
        addChild(match, createIf(notTaken, run));
    }
    free(cases);
}

/* ------------------------------------------------------------------------- */
/*  Rea: names                                                               */
/* ------------------------------------------------------------------------- */

/* The compiler knows a variable outside all functions by its name alone, whichever file declares it,
 * and a constant from its declaration to the end of the function. So the variables of a module get its
 * name in front, `Bank.total`, which is what an importer calls them, and a constant of an inner block
 * gets a number behind its name. A module's functions are called by the long name, too. On the way,
 * what a scope declares twice is reported. */

typedef struct {
    AST *decl;
    char *name;
    char *becomes;     /* what those that mean it are to call it, or NULL */
    int line;
    bool is_routine;
    bool by_value;     /* a constant that the compiler doesn't know: its value takes the place of its name */
    bool ahead;        /* a variable outside all functions whose declaration stands further down */
    int before;        /* the entry before it in its chain, or -1 */
    int used;          /* the number of its last use */
} DeclaredName;

/* The use of a name that nothing declares so far. */
typedef struct {
    const Token *token;
    int number;
} StrangeName;

typedef struct {
    DeclaredName *names;
    int count;
    int capacity;
    int chains[HASHTABLE_SIZE];  /* the newest entry of each hashFunctionName(), or -1 */
    int scope;                   /* the first entry of the innermost scope */
    int blocks;                  /* open here, inside the body of the function or outside all functions */
    int routines;                /* that stand in one another here */
    const char *cls;             /* the class whose body or method this is, or NULL */
    bool is_static;              /* that body is a static member's, which has no object */
    int own;                     /* where the names of that method begin: the class's constants come before the others */
    int uses;                    /* of names, so far */
    int opened;                  /* `uses` where the block at hand begins */
    StrangeName *strange;        /* those inside functions and blocks */
    int strangeCount;
    int strangeCapacity;
    const char *file;            /* the module whose file this is, for what stands beside it; NULL for the program's */
    ReaModuleBindingList *imports;
} NameScopes;

static PSCAL_THREAD_LOCAL int gBlockNameCounter = 0;

/* A name that no program can have: `name@7`. */
static char *numberedName(const char *name) {
    size_t size = strlen(name) + 16;
    char *numbered = (char *)malloc(size);
    if (numbered) snprintf(numbered, size, "%s@%d", name, ++gBlockNameCounter);
    return numbered;
}

/* `name` behind `prefix`, or NULL if there is none. */
static char *prefixedName(const char *prefix, const char *name) {
    size_t size = prefix ? strlen(prefix) + strlen(name) + 1 : 0;
    char *whole = size ? (char *)malloc(size) : NULL;
    if (whole) snprintf(whole, size, "%s%s", prefix, name);
    return whole;
}

static void setTokenText(Token *token, const char *text) {
    char *copy = strdup(text);
    if (!copy) return;
    free(token->value);
    token->value = copy;
    token->length = strlen(copy);
}

/* A declaration gets another name, `token` in it being the one that it had. */
static void renameDeclaration(AST *decl, Token *token, const char *text) {
    setTokenText(token, text);
    astListChanged(decl->type == AST_VAR_DECL ? decl : decl->parent);
}

static DeclaredName *findDeclaredName(NameScopes *n, const char *name, bool isRoutine, int from) {
    for (int i = n->chains[hashFunctionName(name)]; i >= from; i = n->names[i].before) {
        if (n->names[i].is_routine == isRoutine && strcasecmp(n->names[i].name, name) == 0) return &n->names[i];
    }
    return NULL;
}

static void addDeclaredName(NameScopes *n, AST *decl, const Token *token, bool isRoutine, const char *becomes) {
    if (n->count >= n->capacity) {
        int capacity = n->capacity ? n->capacity * 2 : 64;
        DeclaredName *names = (DeclaredName *)realloc(n->names, (size_t)capacity * sizeof(DeclaredName));
        if (!names) {
            fprintf(stderr, "Memory allocation failure noting the names of a program.\n");
            EXIT_FAILURE_HANDLER();
        }
        n->names = names;
        n->capacity = capacity;
    }
    int *chain = &n->chains[hashFunctionName(token->value)];
    n->names[n->count] = (DeclaredName){.decl = decl, .name = reaDupString(token->value),
                                        .becomes = becomes ? reaDupString(becomes) : NULL,
                                        .line = token->line, .is_routine = isRoutine, .before = *chain};
    *chain = n->count++;
}

static void closeNameScope(NameScopes *n, int from, int outer) {
    while (n->count > from) {
        DeclaredName *last = &n->names[--n->count];
        n->chains[hashFunctionName(last->name)] = last->before;
        free(last->name);
        free(last->becomes);
    }
    n->scope = outer;
}

/* The type that `type` stands for: aliases followed, the pointer to a class left out. `cls` is the
 * class's name then, or that of a type nobody knows, such as a type parameter. */
static AST *meaningOfType(AST *type, const char **cls, bool *known) {
    *cls = NULL;
    *known = true;
    for (int steps = 0; type && steps < 64; steps++) {
        if (type->type == AST_POINTER_TYPE && type->right && type->right->type == AST_TYPE_REFERENCE) type = type->right;
        if (type->type == AST_RECORD_TYPE) {
            *cls = type->token ? type->token->value : "";
            return type;
        }
        if (type->type != AST_TYPE_REFERENCE || !type->token || !type->token->value) return type;
        AST *behind = isGenericTypeName(type->token->value) ? NULL : lookupType(type->token->value);
        if (!behind || (!behind->token && behind->type == AST_VARIABLE)) {
            *known = behind != NULL;
            if (behind) freeAST(behind);
            else *cls = type->token->value;
            return type;
        }
        type = behind;
    }
    return type;
}

static bool sameType(AST *a, AST *b) {
    const char *classA, *classB;
    bool knownA, knownB;
    a = meaningOfType(a, &classA, &knownA);
    b = meaningOfType(b, &classB, &knownB);
    if (!a || !b) return a == b;
    if (!knownA || !knownB) return knownA == knownB;
    if (classA || classB) return classA && classB && strcasecmp(classA, classB) == 0;
    if (a->type == AST_ARRAY_TYPE || b->type == AST_ARRAY_TYPE)
        return a->type == b->type && a->child_count == b->child_count && sameType(a->right, b->right);
    return a->var_type == b->var_type;
}

/* A declaration `int f(int x);` and the function itself: the same types all along. */
static bool sameSignature(AST *a, AST *b) {
    if (a->type != b->type || a->child_count != b->child_count) return false;
    for (int i = 0; i < a->child_count; i++) {
        if (a->children[i] && b->children[i] && !sameType(a->children[i]->right, b->children[i]->right)) return false;
    }
    return a->type == AST_PROCEDURE_DECL || sameType(a->right, b->right);
}

static void declareRoutineName(NameScopes *n, AST *decl, const char *prefix) {
    if (!decl->token || !decl->token->value || strchr(decl->token->value, '.')) return; // a method: see collectMethods()
    const char *name = decl->token->value;
    DeclaredName *first = findDeclaredName(n, name, true, n->scope);
    if (!first) {
        char *becomes = prefixedName(prefix, name);
        addDeclaredName(n, decl, decl->token, true, becomes);
        free(becomes);
        return;
    }
    int line = decl->token->line;
    if (!first->decl->is_forward_decl && !decl->is_forward_decl) {
        reportReaLineError(line, "function '%s' is defined twice: line %d has it already.", name, first->line);
        pascal_semantic_error_count++;
    } else if (!sameSignature(first->decl, decl)) {
        reportReaLineError(line, "function '%s' takes or returns something else than line %d says.", name, first->line);
        pascal_semantic_error_count++;
    } else if (first->decl->is_forward_decl != decl->is_forward_decl) {
        // Default values may stand in either of the two, and are looked for in the function itself.
        AST *whole = decl->is_forward_decl ? first->decl : decl, *promise = decl->is_forward_decl ? decl : first->decl;
        for (int i = 0; i < whole->child_count; i++) {
            AST *to = whole->children[i], *from = promise->children[i];
            if (to && from && from->left && !to->left) setLeft(to, copyAST(from->left));
        }
        first->decl = whole;
        if (whole == decl) first->line = line;
    }
}

static AST *findEnclosingFunction(AST *node);
static char *lowerDup(const char *s);

static void dropRoutine(HashTable *table, const char *name) {
    Symbol **link = table ? &table->buckets[hashFunctionName(name)] : NULL;
    while (link && *link && strcasecmp((*link)->name, name) != 0) link = &(*link)->next;
    Symbol *sym = link ? *link : NULL;
    if (!sym) return;
    *link = sym->next;
    if (sym->type_def) freeAST(sym->type_def);
    free(sym->value);
    free(sym->name);
    free(sym);
}

/* A function inside a function or a block has a name of its own, `name@7`, as another block, the class or the program
 * may have a function called the same. The parser has put it into the table under the name that the program gives it. */
static void declareInnerRoutine(NameScopes *n, AST *decl) {
    const char *name = decl->token ? decl->token->value : NULL;
    if (!name || strchr(name, '.')) return;
    AST *outer = findEnclosingFunction(decl);
    HashTable *table = outer ? (HashTable *)outer->symbol_table : procedure_table;
    if (findDeclaredName(n, name, true, n->scope)) {
        declareRoutineName(n, decl, NULL); // twice, or announced above
    } else {
        if (outer || !findDeclaredName(n, name, true, 0)) dropRoutine(table, name);
        char *becomes = numberedName(name);
        addDeclaredName(n, decl, decl->token, true, becomes);
        free(becomes);
    }
    const DeclaredName *known = findDeclaredName(n, name, true, n->scope);
    if (!known || !known->becomes) return;
    renameDeclaration(decl, decl->token, known->becomes);
    if (!table || hashTableLookup(table, known->becomes)) return;
    Symbol *sym = (Symbol *)calloc(1, sizeof(Symbol));
    if (!sym) return;
    sym->name = lowerDup(known->becomes);
    sym->type = decl->var_type;
    sym->type_def = copyAST(decl);
    sym->arity = (uint8_t)countFunctionParams(decl);
    hashTableInsert(table, sym);
}

static void declareValueName(NameScopes *n, AST *decl, const Token *token, const char *becomes, bool byValue) {
    DeclaredName *first = findDeclaredName(n, token->value, false, n->scope);
    if (first) {
        int line = token->line > first->line ? token->line : first->line;
        reportReaLineError(line, "duplicate %s '%s' in this scope: line %d declares it already.",
                           decl->type == AST_CONST_DECL ? "constant" : "variable", token->value,
                           token->line > first->line ? first->line : token->line);
        pascal_semantic_error_count++;
        return;
    }
    addDeclaredName(n, decl, token, false, becomes);
    n->names[n->count - 1].by_value = byValue;
}

static void noteStrangeName(NameScopes *n, const Token *token) {
    if (n->routines == 0 && n->blocks == 0) return;
    if (n->strangeCount >= n->strangeCapacity) {
        int capacity = n->strangeCapacity ? n->strangeCapacity * 2 : 16;
        StrangeName *strange = (StrangeName *)realloc(n->strange, (size_t)capacity * sizeof(StrangeName));
        if (!strange) return;
        n->strange = strange;
        n->strangeCapacity = capacity;
    }
    n->strange[n->strangeCount++] = (StrangeName){token, n->uses};
}

/* Whether the block at hand has used the name that `token` declares now. That was another one, `hidden` or a
 * module's, as a declaration counts from where it stands: the compiler, which takes it for this one, is to call
 * this one something else. It is an error if there is no other. */
static bool isUsedAbove(NameScopes *n, const Token *token, const DeclaredName *hidden) {
    if (hidden) return hidden->used > n->opened;
    int first = n->strangeCount;
    while (first > 0 && n->strange[first - 1].number > n->opened) first--;
    for (int i = first; i < n->strangeCount; i++) {
        const Token *use = n->strange[i].token;
        if (strcasecmp(use->value, token->value) != 0) continue;
        if (findBindingInList(n->imports, use->value)) continue; // `int shapes = Shapes.count();`
        if (countAccessibleExports(use->value, n->imports, NULL, NULL) > 0 || lookupGlobalSymbol(use->value) ||
            lookupProcedure(use->value)) return true;
        reportMissingName(use->line, use->value, token->line);
    }
    return false;
}

static bool isLiteral(const AST *node) {
    return node && (node->type == AST_NUMBER || node->type == AST_STRING || node->type == AST_BOOLEAN || node->type == AST_NIL);
}

/* Turns `node`, which names the constant `decl`, into its value, if that is known. */
static bool becomeConstant(AST *node, const AST *decl) {
    if (!isLiteral(decl->left)) return false;
    Value value = evaluateConstantDeclaration(decl->left, decl->right ? decl->right->var_type : TYPE_UNKNOWN);
    bool done = becomeLiteral(node, &value);
    freeValue(&value);
    return done;
}

/* The member `name` of the class `cls` or of one above it: a constant or else a field. */
static AST *classMember(const char *cls, const char *name, bool constant) {
    for (int up = 0; cls && up <= PSCAL_MAX_RECORD_EMBED_DEPTH; up++) {
        AST *type = lookupType(cls);
        if (!type) return NULL;
        if (type->type != AST_RECORD_TYPE) {
            if (!type->token && type->type == AST_VARIABLE) freeAST(type);
            return NULL;
        }
        for (int i = 0; i < type->child_count; i++) {
            AST *member = type->children[i];
            if (!member || member->type != (constant ? AST_CONST_DECL : AST_VAR_DECL)) continue;
            const Token *token = constant ? member->token : member->child_count > 0 ? member->children[0]->token : NULL;
            if (token && token->value && strcasecmp(token->value, name) == 0) return member;
        }
        cls = type->extra && type->extra->token ? type->extra->token->value : NULL;
    }
    return NULL;
}

static bool isClassName(const char *name) {
    AST *type = lookupType(name);
    bool is = type && type->type == AST_RECORD_TYPE;
    if (type && !type->token && type->type == AST_VARIABLE) freeAST(type);
    return is;
}

/* Turns `node`, which reads or calls the static member `name` of the class `cls` or of one above it, or a value of
 * the enumeration `cls`, into the variable or function that it is (reaNameStatic() names those). A module's becomes
 * `Shapes.Shape$count`, as any other name of a module that is written with it. False if there is none. */
static bool becomeStatic(NameScopes *n, AST *node, const char *cls, const char *name) {
    bool call = node->type == AST_PROCEDURE_CALL;
    char from[MAX_SYMBOL_LENGTH], member[MAX_SYMBOL_LENGTH * 2];
    snprintf(from, sizeof(from), "%s", cls);
    snprintf(member, sizeof(member), "%s", name);
    for (int up = 0; from[0] && up <= PSCAL_MAX_RECORD_EMBED_DEPTH; up++) {
        char full[MAX_SYMBOL_LENGTH * 3 + 2];
        snprintf(full, sizeof(full), "%s$%s", from, member);
        const DeclaredName *known = findDeclaredName(n, full, call, 0);
        if (!known && call) known = findDeclaredName(n, full, false, 0); // which is no function, as is said later
        const char *module = NULL;
        for (int i = 0; !known && !module && n->imports && i < n->imports->count; i++) {
            const ReaModuleBinding *binding = &n->imports->items[i];
            if (binding->module && findModuleExport(binding->module, full)) module = binding->alias;
        }
        if (known || module) {
            int line = node->token && node->token->line > 0 ? node->token->line : lineOfTree(node);
            if (call && node->left) { // the class, which stands among the arguments as well
                AST *of = node->left;
                node->left = NULL;
                if (node->child_count > 0 && node->children[0] != of) freeAST(of);
                adjustCallChildrenForModule(node);
            }
            if (call) {
                setTokenText(node->token, known && known->becomes ? known->becomes : full);
                if (module) {
                    AST *of = newASTNode(AST_VARIABLE, newToken(TOKEN_IDENTIFIER, module, line, 0));
                    addChild(node, NULL);
                    for (int i = node->child_count - 1; i > 0; i--) node->children[i] = node->children[i - 1];
                    node->children[0] = of;
                    setLeft(node, of);
                }
                return true;
            }
            if (node->type == AST_FIELD_ACCESS) {
                freeAST(node->left);
                freeAST(node->right);
                node->left = node->right = NULL;
            }
            if (node->token) freeToken(node->token);
            node->token = newToken(TOKEN_IDENTIFIER, known && known->becomes ? known->becomes : full, line, 0);
            node->type = AST_VARIABLE;
            setTypeAST(node, TYPE_UNKNOWN);
            if (module) {
                AST *right = newASTNode(AST_VARIABLE, node->token);
                node->type = AST_FIELD_ACCESS;
                setLeft(node, newASTNode(AST_VARIABLE, newToken(TOKEN_IDENTIFIER, module, line, 0)));
                setRight(node, right);
            }
            return true;
        }
        AST *type = lookupType(from);
        bool record = type && type->type == AST_RECORD_TYPE;
        if (type && !type->token && type->type == AST_VARIABLE) freeAST(type);
        const char *above = record && type->extra && type->extra->token ? type->extra->token->value : "";
        char next[MAX_SYMBOL_LENGTH];
        snprintf(next, sizeof(next), "%s", above);
        memcpy(from, next, sizeof(from));
    }
    return false;
}

/* The declaration of the constant that a name of becomeStatic() stands for, or NULL. */
static const DeclaredName *declaredAs(NameScopes *n, const AST *node) {
    for (int i = n->count - 1; node->type == AST_VARIABLE && i >= 0; i--) {
        const DeclaredName *known = &n->names[i];
        if (!known->is_routine && strcasecmp(known->becomes ? known->becomes : known->name, node->token->value) == 0) return known;
    }
    return NULL;
}

/* Whether a variable takes the name of a class or an enumeration away. `Shape shape` leaves `Shape.count` alone. */
static bool isHidden(NameScopes *n, const char *name) {
    const DeclaredName *known = findDeclaredName(n, name, false, 0);
    return known && strcmp(known->name, name) == 0;
}

/* The same for `Shape.count` and `Color.RED`; `written` if it is given a value. */
static bool settleStatic(NameScopes *n, AST *access, bool written) {
    const char *of = access->left && access->left->type == AST_VARIABLE && access->left->token ? access->left->token->value : NULL;
    const char *member = access->right && access->right->token ? access->right->token->value : NULL;
    if (!of || !member || isHidden(n, of) || !becomeStatic(n, access, of, member)) return false;
    const DeclaredName *known = declaredAs(n, access);
    if (known && known->decl && known->decl->type == AST_CONST_DECL) {
        if (written) reportConstWrite(access->token->line, known->name, NULL);
        else becomeConstant(access, known->decl);
    }
    return true;
}

/* The constant of its class that `name` is in a method, unless the method itself declares that name. */
static AST *constantOfClass(NameScopes *n, const char *name, const DeclaredName *known) {
    if (!n->cls || (known && known - n->names >= n->own)) return NULL;
    return classMember(n->cls, name, true);
}

/* The constant that `name` is here, or NULL. */
static AST *constantCalled(NameScopes *n, const char *name) {
    DeclaredName *known = findDeclaredName(n, name, false, 0);
    AST *own = constantOfClass(n, name, known);
    if (own) return own;
    if (known) return known->decl->type == AST_CONST_DECL ? known->decl : NULL;
    ReaModuleExport *found = NULL;
    int count = countAccessibleExports(name, n->imports, NULL, &found);
    return count == 1 && found->kind == REA_MODULE_EXPORT_CONST ? found->decl : NULL;
}

/* The constant that `access` reads from a module or a class, `Units.INCH`. */
static AST *constantOf(NameScopes *n, const AST *access) {
    const char *of = access->left && access->left->type == AST_VARIABLE && access->left->token ? access->left->token->value : NULL;
    const char *member = access->right && access->right->token ? access->right->token->value : NULL;
    if (!of || !member || findDeclaredName(n, of, false, 0)) return NULL;
    ReaModuleBinding *binding = findBindingInList(n->imports, of);
    if (!binding) return classMember(of, member, true);
    ReaModuleExport *exp = findModuleExport(binding->module, member);
    return exp && exp->kind == REA_MODULE_EXPORT_CONST ? exp->decl : NULL;
}

/* In the value of a constant, a field or a parameter the constants themselves become their values: a call that
 * leaves the parameter out may be in another file, or where a local variable has the constant's name. */
static void fillInConstants(NameScopes *n, AST *expr) {
    if (!expr || astNoRoomFor(expr)) return;
    if (expr->type == AST_VARIABLE || expr->type == AST_FIELD_ACCESS) {
        AST *decl = expr->type == AST_FIELD_ACCESS ? constantOf(n, expr)
                    : expr->token && expr->token->value ? constantCalled(n, expr->token->value) : NULL;
        if (decl) becomeConstant(expr, decl);
        return;
    }
    fillInConstants(n, astOwnLeft(expr));
    fillInConstants(n, expr->right);
    fillInConstants(n, expr->extra);
    for (int i = 0; i < expr->child_count; i++) fillInConstants(n, expr->children[i]);
}

/* What a type is called where it is declared: a class by its name. */
static const char *typeName(const AST *type) {
    const AST *cls = type->var_type == TYPE_POINTER ? type->right : NULL;
    return cls && cls->token && cls->token->value ? cls->token->value : reaKindName(type->var_type);
}

/* Whether something of `type` can hold `value`, which evaluateConstantDeclaration() has converted if it can be. */
static bool kindHolds(VarType type, const Value *value) {
    VarType have = VALUE_TYPE(*value);
    if (type == have || type == TYPE_UNKNOWN || type == TYPE_VOID || have == TYPE_UNKNOWN || have == TYPE_VOID) return true;
    if (isIntegerFamilyType(type)) return isIntegerFamilyType(have);
    if (isRealType(type)) return isRealType(have);
    if (isPascalStringType(type)) return isPascalStringType(have);
    if (isPascalCharType(type)) return isPascalCharType(have);
    return type == TYPE_POINTER && have == TYPE_NIL;
}

/* The numbers from the smallest to the largest of a type with fewer than 64 bits, uint64 has its own. */
static bool numberFits(VarType type, const Value *value) {
    int bits = 0;
    switch (type) {
        case TYPE_INT8: case TYPE_UINT8: case TYPE_BYTE: bits = 8; break;
        case TYPE_INT16: case TYPE_UINT16: case TYPE_WORD: bits = 16; break;
        case TYPE_INT32: case TYPE_UINT32: bits = 32; break;
        default: break;
    }
    if (!isIntegerFamilyType(type) || !isIntegerFamilyType(VALUE_TYPE(*value))) return true;
    bool large = VALUE_TYPE(*value) == TYPE_UINT64 && AS_INTEGER(*value) < 0;
    bool any_sign = type == TYPE_INT8 || type == TYPE_INT16 || type == TYPE_INT32 || type == TYPE_INT64;
    long long number = AS_INTEGER(*value);
    if (large) return type == TYPE_UINT64;
    if (!any_sign && number < 0) return false;
    if (!bits) return true;
    long long top = 1LL << (any_sign ? bits - 1 : bits);
    return number < top && number >= -top;
}

/* A constant whose value is of another kind than its type, or has no room in it. */
static void checkConstantType(const AST *decl) {
    if (!decl->left || !decl->right || !decl->token || decl->var_type == TYPE_ARRAY || !isLiteral(decl->left)) return;
    VarType type = decl->right->var_type;
    Value value = evaluateConstantDeclaration(decl->left, type);
    if (!kindHolds(type, &value)) {
        reportReaLineError(decl->token->line, "the constant '%s' is declared %s, and its value is %s.", decl->token->value,
                           typeName(decl->right), reaKindName(VALUE_TYPE(value)));
        pascal_semantic_error_count++;
    } else if (!numberFits(type, &value)) {
        reportReaLineError(decl->token->line, "the value of the constant '%s' has no room in %s.", decl->token->value,
                           reaKindName(type));
        pascal_semantic_error_count++;
    }
    freeValue(&value);
}

/* `int a[2] = ["x", 3]`: what is a literal in the list must be what the array holds. */
static void checkListedValues(const AST *decl) {
    const AST *type = decl->right;
    AST *list = decl->left;
    if (!type || type->type != AST_ARRAY_TYPE || !type->right || !list || list->type != AST_ARRAY_LITERAL) return;
    const Token *name = decl->token ? decl->token : decl->child_count > 0 && decl->children[0] ? decl->children[0]->token : NULL;
    VarType holds = type->right->var_type;
    for (int i = 0; i < list->child_count; i++) {
        AST *item = list->children[i];
        if (!item || !isLiteral(item)) continue;
        Value value = evaluateConstantDeclaration(item, holds);
        if (!kindHolds(holds, &value)) {
            reportReaLineError(item->token ? item->token->line : declarationLine(list), "'%s' holds %s, and value %d here is %s.",
                               name ? name->value : "", typeName(type->right), i + 1, reaKindName(VALUE_TYPE(value)));
            pascal_semantic_error_count++;
        } else {
            becomeLiteral(item, &value);
        }
        freeValue(&value);
    }
}

/* The first name in the value of a constant, where all constants are their values already. */
static const Token *nameLeftIn(const AST *expr) {
    if (!expr || astNoRoomFor(expr) || expr->type == AST_FIELD_ACCESS || expr->type == AST_PROCEDURE_CALL) return NULL;
    if (expr->type == AST_VARIABLE) return expr->token;
    const Token *name = expr->left ? nameLeftIn(expr->left) : NULL;
    if (!name) name = nameLeftIn(expr->right);
    for (int i = 0; !name && i < expr->child_count; i++) name = nameLeftIn(expr->children[i]);
    return name;
}

/* What declares the constant or variable `name` in `list`, a block, a class or a program's declarations. */
static const AST *declarationIn(const AST *list, const char *name) {
    for (int i = 0; list && i < list->child_count; i++) {
        const AST *decl = list->children[i];
        if (!decl) continue;
        if (decl->type == AST_COMPOUND && isDeclarationCompound((AST *)decl)) {
            const AST *inside = declarationIn(decl, name);
            if (inside) return inside;
        }
        bool constant = decl->type == AST_CONST_DECL;
        for (int j = 0; (constant || decl->type == AST_VAR_DECL) && j < (constant ? 1 : decl->child_count); j++) {
            const Token *token = constant ? decl->token : decl->children[j] ? decl->children[j]->token : NULL;
            if (token && token->value && strcasecmp(token->value, name) == 0) return decl;
        }
    }
    return NULL;
}

/* The same for where `decl` itself stands. */
static const AST *declarationBeside(const AST *decl, const char *name) {
    const AST *list = decl->parent, *block = list ? list->parent : NULL;
    const AST *found = declarationIn(list, name);
    for (int i = 0; !found && block && block->type == AST_BLOCK && i < block->child_count; i++) {
        found = declarationIn(block->children[i], name);
    }
    return found;
}

/* Says which name in the value of a constant or in the default of a field, `what`, is no constant; false if it is
 * something else that has no value here. */
static bool reportNameInValue(NameScopes *n, const AST *decl, const char *what) {
    const Token *name = nameLeftIn(decl->left);
    const DeclaredName *known = name ? findDeclaredName(n, name->value, false, 0) : NULL;
    ReaModuleExport *found = NULL;
    if (name && !known) countAccessibleExports(name->value, n->imports, NULL, &found);
    const AST *below = name && !known && !found ? declarationBeside(decl, name->value) : NULL;
    bool field = name && !known && n->cls && classMember(n->cls, name->value, false);
    if (field || (known && known->decl->type == AST_VAR_DECL) || (below && below->type == AST_VAR_DECL) ||
        (found && found->kind == REA_MODULE_EXPORT_VAR)) {
        reportReaLineError(name->line, "%s must be a constant, and '%s' is a %s.", what, name->value,
                           field ? "field" : "variable");
        pascal_semantic_error_count++;
        return true;
    }
    if (!name || known || found || findDeclaredName(n, name->value, true, 0) || lookupProcedure(name->value)) return false;
    reportMissingName(name->line, name->value, below ? declarationLine((AST *)below) : 0);
    return true;
}

/* Gives the constant its value. `say` is false for a second copy of a declaration, whose errors are known. */
static void settleConstant(NameScopes *n, AST *decl, bool say) {
    if (!decl->left || decl->var_type == TYPE_ARRAY || isLiteral(decl->left)) return;
    fillInConstants(n, decl->left);
    // A constant that is still a name is declared further down, though the compiler knows it already
    Value value = nameLeftIn(decl->left) ? makeVoid()
                  : evaluateConstantDeclaration(decl->left, decl->right ? decl->right->var_type : TYPE_UNKNOWN);
    if (!becomeLiteral(decl->left, &value)) {
        if (say && !reportNameInValue(n, decl, "the value of a constant")) {
            reportReaLineError(declarationLine(decl), "Constant '%s' must be compile-time evaluable.", decl->token->value);
            pascal_semantic_error_count++;
        }
        Value nothing = makeInt(0);
        becomeLiteral(decl->left, &nothing); // so that this is said once
        freeAST(decl->right);
        decl->right = NULL;
    }
    if (!decl->right) setTypeAST(decl, VALUE_TYPE(value));
    freeValue(&value);
}

/* What stands outside all functions, of a program or a module, belongs to one scope, wherever it stands. The
 * names of a module begin with `Shapes.`, and those beside it in its file, which nobody else sees, with `Shapes.@`. */
static void declareOutside(NameScopes *n, AST *decl, const char *prefix) {
    if (!decl) return;
    if (decl->type == AST_COMPOUND && (decl->is_global_scope || isDeclarationCompound(decl))) {
        for (int i = 0; i < decl->child_count; i++) declareOutside(n, decl->children[i], prefix);
    } else if (decl->type == AST_FUNCTION_DECL || decl->type == AST_PROCEDURE_DECL) {
        declareRoutineName(n, decl, prefix);
    } else if (decl->type == AST_CONST_DECL && decl->token && decl->token->value) {
        settleConstant(n, decl, true);
        checkConstantType(decl);
        char *becomes = prefixedName(prefix, decl->token->value);
        declareValueName(n, decl, decl->token, becomes, prefix != NULL);
        free(becomes);
        if (!prefix && isLiteral(decl->left)) {
            Value value = evaluateConstantDeclaration(decl->left, decl->right ? decl->right->var_type : TYPE_UNKNOWN);
            addCompilerConstant(decl->token->value, &value, decl->token->line);
            freeValue(&value);
        }
    } else if (decl->type == AST_VAR_DECL) {
        for (int i = 0; i < decl->child_count; i++) {
            const Token *token = decl->children[i] ? decl->children[i]->token : NULL;
            if (!token || !token->value) continue;
            char *becomes = prefixedName(prefix, token->value);
            int entry = n->count;
            declareValueName(n, decl, token, becomes, false);
            if (n->count > entry) n->names[entry].ahead = true;
            free(becomes);
        }
    }
}

static void settleNames(NameScopes *n, AST *node);
static void settleRoutine(NameScopes *n, AST *routine);

static void settleOutside(NameScopes *n, AST *decl, const char *prefix) {
    if (!decl) return;
    if (decl->type == AST_COMPOUND && (decl->is_global_scope || isDeclarationCompound(decl))) {
        for (int i = 0; i < decl->child_count; i++) settleOutside(n, decl->children[i], prefix);
    } else if (decl->type == AST_VAR_DECL || decl->type == AST_CONST_DECL) {
        // The value of a static member may name others of its class
        const Token *member = decl->type == AST_VAR_DECL && decl->child_count > 0 ? decl->children[0]->token : NULL;
        const char *mark = member && member->value ? strchr(member->value, '$') : NULL;
        char cls[MAX_SYMBOL_LENGTH];
        if (mark) {
            snprintf(cls, sizeof(cls), "%.*s", (int)(mark - member->value), member->value);
            n->cls = cls;
            n->own = n->count;
            n->is_static = true;
        }
        settleNames(n, decl->left);
        if (mark) {
            n->cls = NULL;
            n->is_static = false;
        }
        settleNames(n, decl->right);
        checkListedValues(decl);
        bool isConstant = decl->type == AST_CONST_DECL;
        for (int i = 0; !isConstant && i < decl->child_count; i++) {
            const Token *token = decl->children[i] ? decl->children[i]->token : NULL;
            DeclaredName *known = token && token->value ? findDeclaredName(n, token->value, false, 0) : NULL;
            if (known) known->ahead = false;
        }
        for (int i = 0; prefix && i < (isConstant ? 1 : decl->child_count); i++) {
            Token *token = isConstant ? decl->token : decl->children[i] ? decl->children[i]->token : NULL;
            char *prefixed = token && token->value ? prefixedName(prefix, token->value) : NULL;
            if (prefixed) renameDeclaration(decl, token, prefixed);
            free(prefixed);
        }
    } else if (decl->type == AST_FUNCTION_DECL || decl->type == AST_PROCEDURE_DECL) {
        settleRoutine(n, decl);
        // The compiler puts the module's name in front
        const char *mark = prefix ? strchr(prefix, '@') : NULL;
        char *marked = mark && decl->token && decl->token->value && !strchr(decl->token->value, '.')
                           ? prefixedName(mark, decl->token->value) : NULL;
        if (marked) renameDeclaration(decl, decl->token, marked);
        free(marked);
    } else {
        settleNames(n, decl);
    }
}

/* `case RED ->`: a constant's name is its value there; any other name is a new variable. */
static bool isConstantName(NameScopes *n, const char *name) {
    if (constantCalled(n, name)) return true;
    if (findDeclaredName(n, name, false, 0)) return false;
    ReaModuleExport *found = NULL; // in more than one module, perhaps
    return countAccessibleExports(name, n->imports, NULL, &found) > 0 && found->kind == REA_MODULE_EXPORT_CONST;
}

/* Whether `name` is a variable, a constant or a function here or in an imported module. */
static bool isNamedOutside(NameScopes *n, const char *name) {
    ReaModuleExport *found = NULL;
    return findDeclaredName(n, name, false, 0) || constantCalled(n, name) ||
           countAccessibleExports(name, n->imports, NULL, &found) > 0;
}

/* The name in a default value that means nothing where the value is filled in, which is at the call: one of the
 * function's parameters, or 'myself'. */
static const Token *nameOfTheRoutine(const AST *value, const AST *routine) {
    if (!value || astNoRoomFor(value)) return NULL;
    const Token *token = value->type == AST_VARIABLE ? value->token : NULL;
    if (token && token->value) {
        if (strcasecmp(token->value, "myself") == 0) return token;
        for (int i = 0; i < routine->child_count; i++) {
            const AST *param = routine->children[i];
            for (int j = 0; param && param->type == AST_VAR_DECL && j < param->child_count; j++) {
                const Token *name = param->children[j] ? param->children[j]->token : NULL;
                if (name && name->value && strcasecmp(name->value, token->value) == 0) return token;
            }
        }
    }
    const Token *found = nameOfTheRoutine(value->left, routine);
    if (!found) found = nameOfTheRoutine(value->right, routine);
    if (!found) found = nameOfTheRoutine(value->extra, routine);
    for (int i = 0; !found && i < value->child_count; i++) found = nameOfTheRoutine(value->children[i], routine);
    return found;
}

static void settleRoutine(NameScopes *n, AST *routine) {
    int outer = n->scope, from = n->count, blocks = n->blocks;
    const char *outerClass = n->cls;
    int outerOwn = n->own;
    char cls[MAX_SYMBOL_LENGTH];
    const char *dot = routine->token && routine->token->value ? strpbrk(routine->token->value, ".$") : NULL;
    bool outerStatic = n->is_static;
    if (dot) n->is_static = *dot == '$';
    if (dot && (size_t)(dot - routine->token->value) < sizeof(cls)) {
        snprintf(cls, sizeof(cls), "%.*s", (int)(dot - routine->token->value), routine->token->value);
        // A function inside a method belongs to the same class
        if (!n->cls || strcasecmp(n->cls, cls) != 0) n->own = n->count;
        n->cls = cls;
    }
    n->routines++;
    for (int i = 0; i < routine->child_count; i++) {
        AST *param = routine->children[i];
        if (!param || param->type != AST_VAR_DECL) continue;
        settleNames(n, param->right);
        const Token *own = nameOfTheRoutine(param->left, routine);
        bool object = own && strcasecmp(own->value, "myself") == 0;
        if (object || (own && !isNamedOutside(n, own->value))) {
            reportReaLineError(own->line, "the default value of a parameter cannot use %s'%s': it is worked out where the "
                                          "function is called.", object ? "" : "the parameter ", object ? "my" : own->value);
            pascal_semantic_error_count++;
            freeAST(param->left);
            param->left = newASTNode(AST_NIL, NULL); // so that no call is reported as well
            param->left->parent = param;
            continue;
        }
        fillInConstants(n, param->left);
        settleNames(n, param->left);
    }
    n->scope = from;
    n->blocks = -1; // the body is a block itself
    for (int i = 0; i < routine->child_count; i++) {
        AST *param = routine->children[i];
        if (!param || param->type != AST_VAR_DECL) continue;
        for (int j = 0; j < param->child_count; j++) {
            const AST *var = param->children[j];
            if (var && var->token && var->token->value) addDeclaredName(n, param, var->token, false, NULL);
        }
    }
    settleNames(n, routine->right);
    settleNames(n, routine->extra);
    closeNameScope(n, from, outer);
    n->routines--;
    n->blocks = blocks;
    n->cls = outerClass;
    n->own = outerOwn;
    n->is_static = outerStatic;
}

/* `first` says that this is the class's declaration, and not the copy of it in the type table. */
static void settleFields(NameScopes *n, AST *record, const char *cls, bool first) {
    const char *outerClass = n->cls;
    int outerOwn = n->own;
    n->cls = cls;
    n->own = n->count;
    for (int i = 0; record && i < record->child_count; i++) {
        AST *member = record->children[i];
        if (!member || (member->type != AST_VAR_DECL && member->type != AST_CONST_DECL)) continue;
        if (member->type == AST_CONST_DECL) {
            settleConstant(n, member, first);
            if (first) checkConstantType(member);
        } else if (member->left && !reaIsConstantDefault(member->left)) {
            // The parser has left it, as it names something that may be a module's constant
            VarType type = member->right ? member->right->var_type : TYPE_UNKNOWN;
            fillInConstants(n, member->left);
            Value value = nameLeftIn(member->left) ? makeVoid() : evaluateConstantDeclaration(member->left, type);
            becomeLiteral(member->left, &value);
            freeValue(&value);
            char why[256];
            if (!reaDefaultFits(member->left, type, why, sizeof(why))) {
                if (first && !reportNameInValue(n, member, "the default of a field")) {
                    reportReaLineError(declarationLine(member), "%s", why);
                    pascal_semantic_error_count++;
                }
                freeAST(member->left);
                member->left = NULL;
            }
        }
        settleNames(n, member->left);
        settleNames(n, member->right);
    }
    n->cls = outerClass;
    n->own = outerOwn;
}

/* Turns the bare `name` of a member of the class into `my.name`. */
static void becomeMember(AST *node) {
    int line = node->token->line;
    AST *member = newASTNode(AST_VARIABLE, node->token);
    AST *myself = newASTNode(AST_VARIABLE, newToken(TOKEN_IDENTIFIER, "myself", line, 0));
    setTypeAST(myself, TYPE_POINTER);
    node->type = AST_FIELD_ACCESS;
    setLeft(node, myself);
    setRight(node, member);
}

/* A name on its own; `written` if it is given a value, so that it stays a name. */
static void settleName(NameScopes *n, AST *node, bool written) {
    const char *name = node->token ? node->token->value : NULL;
    if (!name) return;
    n->uses++;
    DeclaredName *known = findDeclaredName(n, name, false, 0);
    if (known) known->used = n->uses;
    const AST *constant = constantOfClass(n, name, known);
    if (constant) {
        if (written || !becomeConstant(node, constant)) becomeMember(node);
        return;
    }
    if (n->cls && strcasecmp(name, "myself") != 0 && !(known && known - n->names >= n->own)) {
        char wanted[MAX_SYMBOL_LENGTH];
        snprintf(wanted, sizeof(wanted), "%s", name);
        if (becomeStatic(n, node, n->cls, wanted)) return;
    }
    if (!known) known = findDeclaredName(n, name, true, 0);
    if (known) {
        if (known->ahead && n->routines == 0) {
            if (findBindingInList(n->imports, name)) return; // `int shapes = Shapes.count();`: still the module
            reportMissingName(node->token->line, name, known->line);
        }
        if (!written && known->by_value && becomeConstant(node, known->decl)) return;
        if (written && known->decl && known->decl->type == AST_CONST_DECL) reportConstWrite(node->token->line, name, NULL);
        if (known->becomes) setTokenText(node->token, known->becomes);
    } else if (n->cls && n->routines > 0 && strcasecmp(name, "myself") != 0 && classMember(n->cls, name, false) &&
               countAccessibleExports(name, n->imports, NULL, NULL) == 0) {
        if (n->is_static) {
            reportReaLineError(node->token->line, "'%s' is a field of this class, and a static member has no object to "
                               "read it from.", name);
        } else {
            reportReaLineError(node->token->line, "'%s' is a field of this class: write 'my.%s'.", name, name);
        }
        pascal_semantic_error_count++;
        becomeMember(node);
    } else {
        noteStrangeName(n, node->token);
    }
}

static const char *whyOutOfReach(const char *name);

/* `Grid.SIZE`, a constant of the class; true if that is what `access` reads or is meant to read. */
static bool settleClassMember(NameScopes *n, AST *access, bool written) {
    const char *of = access->left && access->left->type == AST_VARIABLE && access->left->token ? access->left->token->value : NULL;
    const char *member = access->right && access->right->token ? access->right->token->value : NULL;
    if (settleStatic(n, access, written)) return true;
    if (!of || !member || findDeclaredName(n, of, false, 0) || !isClassName(of) || whyOutOfReach(of)) return false;
    AST *constant = classMember(of, member, true);
    const ReaModuleBinding *namesake = findBindingInList(n->imports, of); // `Shape.SIDES`: of the module, or of its class?
    if (namesake && (!constant || findModuleExport(namesake->module, member))) return false;
    if (constant && !written && becomeConstant(access, constant)) return true;
    if (constant && !written) return false; // its value isn't one, which the compiler says
    int line = access->right->token->line;
    if (constant) {
        reportConstWrite(line, member, NULL);
    } else {
        reportReaLineError(line, "'%s' is a class and not an object: '%s' is no constant and no static member that it has.", of, member);
        pascal_semantic_error_count++;
    }
    Value nothing = makeInt(0);
    becomeLiteral(access, &nothing);
    return true;
}

/* What an assignment writes to: names stay names there, but for those in an index. */
static void settleTarget(NameScopes *n, AST *target) {
    if (!target || astNoRoomFor(target)) return;
    if (target->type == AST_VARIABLE) {
        settleName(n, target, true);
    } else if (target->type == AST_ARRAY_ACCESS) {
        settleTarget(n, astOwnLeft(target));
        for (int i = 0; i < target->child_count; i++) settleNames(n, target->children[i]);
    } else if (target->type != AST_FIELD_ACCESS || !settleClassMember(n, target, true)) {
        settleNames(n, target);
    }
}

static void settleNames(NameScopes *n, AST *node) {
    if (!node || astNoRoomFor(node)) return;
    int outer = n->scope, from = n->count;
    switch (node->type) {
        case AST_USES_CLAUSE:
        case AST_IMPORT:
            return;
        case AST_BLOCK: {
            const AST *module = node->parent && node->parent->type == AST_MODULE ? node->parent : NULL;
            char *prefix = module && module->token ? prefixedName(module->token->value, ".")
                           : n->file               ? prefixedName(n->file, ".@") : NULL;
            n->scope = from;
            for (int part = 0; part < node->child_count; part++) {
                AST *list = node->children[part];
                for (int i = 0; list && i < list->child_count; i++) declareOutside(n, list->children[i], prefix);
            }
            for (int part = 0; part < node->child_count; part++) {
                AST *list = node->children[part];
                for (int i = 0; list && i < list->child_count; i++) settleOutside(n, list->children[i], prefix);
            }
            free(prefix);
            closeNameScope(n, from, outer);
            return;
        }
        case AST_COMPOUND: {
            bool opens = !node->is_global_scope && !isDeclarationCompound(node);
            int opened = n->opened;
            if (opens) {
                n->scope = from;
                n->blocks++;
                n->opened = n->uses;
            }
            for (int i = 0; i < node->child_count; i++) settleNames(n, node->children[i]);
            if (opens) {
                n->blocks--;
                n->opened = opened;
                closeNameScope(n, from, outer);
            }
            return;
        }
        case AST_FUNCTION_DECL:
        case AST_PROCEDURE_DECL:
            declareInnerRoutine(n, node);
            settleRoutine(n, node);
            return;
        case AST_VAR_DECL:
            settleNames(n, node->left);
            settleNames(n, node->right);
            checkListedValues(node);
            for (int i = 0; i < node->child_count; i++) {
                const AST *var = node->children[i];
                if (!var || !var->token || !var->token->value) continue;
                const DeclaredName *hidden = findDeclaredName(n, var->token->value, false, 0);
                // Outside all functions the compiler would take it for the constant that it hides
                bool taken = hidden && n->routines == 0 && hidden->decl->type == AST_CONST_DECL;
                char *becomes = taken || isUsedAbove(n, var->token, hidden) ? numberedName(var->token->value) : NULL;
                declareValueName(n, node, var->token, becomes, false);
                if (becomes) renameDeclaration(node, var->token, becomes);
                free(becomes);
            }
            return;
        case AST_CONST_DECL:
            settleConstant(n, node, true);
            checkConstantType(node);
            settleNames(n, node->left);
            settleNames(n, node->right);
            checkListedValues(node);
            if (!node->token || !node->token->value) return;
            {
                bool above = isUsedAbove(n, node->token, findDeclaredName(n, node->token->value, false, 0));
                char *becomes = above || n->blocks > 0 ? numberedName(node->token->value) : NULL;
                declareValueName(n, node, node->token, becomes, true);
                if (becomes) renameDeclaration(node, node->token, becomes);
                free(becomes);
            }
            return;
        case AST_TYPE_DECL:
            if (node->left && node->left->type == AST_RECORD_TYPE) {
                const char *cls = node->token ? node->token->value : NULL;
                settleFields(n, node->left, cls, true);
                // `new` makes its objects from the type table's own copy
                AST *copy = cls ? lookupType(cls) : NULL;
                if (copy && copy != node->left && copy->type == AST_RECORD_TYPE) settleFields(n, copy, cls, false);
            } else {
                settleNames(n, node->left);
            }
            return;
        case AST_VARIABLE:
            settleName(n, node, false);
            return;
        case AST_FIELD_ACCESS:
            if (!settleClassMember(n, node, false)) settleNames(n, node->left);
            return;
        case AST_ASSIGN:
            settleTarget(n, node->left);
            settleNames(n, node->right);
            return;
        case AST_NEW:
            for (int i = 0; i < node->child_count; i++) settleNames(n, node->children[i]);
            for (int i = 0; node->extra && i < node->extra->child_count; i++) {
                const AST *field = node->extra->children[i];
                if (!field) continue;
                settleNames(n, field->right);
                const Token *name = field->left ? field->left->token : NULL;
                if (name && node->token && classMember(node->token->value, name->value, true)) {
                    reportConstWrite(name->line, name->value, NULL);
                }
            }
            return;
        case AST_PROCEDURE_CALL:
            if (node->left && node->left->type == AST_VARIABLE && node->left->token && node->left->token->value &&
                node->i_val != 1 && node->token && node->token->value &&
                !isHidden(n, node->left->token->value) &&
                becomeStatic(n, node, node->left->token->value, node->token->value)) {
                // `Shape.make(3)`
            } else if (n->cls && !node->left && node->i_val != 1 && node->token && node->token->value &&
                       !(findDeclaredName(n, node->token->value, true, n->own)) &&
                       becomeStatic(n, node, n->cls, node->token->value)) {
                // `make(3)` in a method of Shape
            } else if (!node->left && node->i_val != 1 && node->token && node->token->value) {
                DeclaredName *known = findDeclaredName(n, node->token->value, true, 0);
                // A variable may hold the function
                if (!known) known = findDeclaredName(n, node->token->value, false, 0);
                if (known && known->becomes) setTokenText(node->token, known->becomes);
            }
            settleNames(n, astOwnLeft(node));
            for (int i = 0; i < node->child_count; i++) {
                if (callChangesArgument(node, i)) settleTarget(n, node->children[i]);
                else settleNames(n, node->children[i]);
            }
            return;
        case AST_MATCH:
            for (int i = 0; i < node->child_count; i++) {
                AST *pattern = node->children[i] ? node->children[i]->left : NULL;
                if (pattern && pattern->type == AST_PATTERN_BINDING && isConstantName(n, pattern->token->value)) {
                    pattern->type = AST_VARIABLE;
                }
            }
            expandMatch(node);
            settleNames(n, node);
            return;
        default:
            break;
    }
    settleNames(n, astOwnLeft(node));
    settleNames(n, node->right);
    settleNames(n, node->extra);
    for (int i = 0; i < node->child_count; i++) settleNames(n, node->children[i]);
}

static void declareTypeNames(AST *node);

static void settleNamesOf(AST *root, ReaModuleBindingList *imports) {
    declareTypeNames(root);
    const AST *module = gImportingModulePath ? findModuleNode(root) : NULL;
    NameScopes n = {.imports = imports, .file = module && module->token ? module->token->value : NULL};
    for (int i = 0; i < HASHTABLE_SIZE; i++) n.chains[i] = -1;
    settleNames(&n, root);
    closeNameScope(&n, 0, 0);
    free(n.names);
    free(n.strange);
}

/* ------------------------------------------------------------------------- */
/*  Rea: types                                                               */
/* ------------------------------------------------------------------------- */

/* The types that the program and its modules declare; they share one table. */
typedef struct {
    const AST *decl;
    const char *path;
} DeclaredTypeName;

static PSCAL_THREAD_LOCAL DeclaredTypeName *gDeclaredTypes = NULL;
static PSCAL_THREAD_LOCAL int gDeclaredTypeCount = 0;
static PSCAL_THREAD_LOCAL NameIndex gDeclaredTypeIndex;
static PSCAL_THREAD_LOCAL int gDeclaredTypeCapacity = 0;
static PSCAL_THREAD_LOCAL bool gTypeDeclaredTwice = false;

/* The type names an error has been reported about: what a variable of one has or lacks is no news then. */
static PSCAL_THREAD_LOCAL char **gWrongTypes = NULL;
static PSCAL_THREAD_LOCAL int gWrongTypeCount = 0;

static bool isWrongType(const char *name) {
    for (int i = 0; name && i < gWrongTypeCount; i++) {
        if (strcasecmp(gWrongTypes[i], name) == 0) return true;
    }
    return false;
}

static void noteWrongType(const char *name) {
    if (isWrongType(name)) return;
    char **types = (char **)realloc(gWrongTypes, (size_t)(gWrongTypeCount + 1) * sizeof(*types));
    char *copy = strdup(name);
    if (types) gWrongTypes = types;
    if (types && copy) gWrongTypes[gWrongTypeCount++] = copy;
    else free(copy);
}

static void clearDeclaredTypes(void) {
    free(gDeclaredTypes);
    gDeclaredTypes = NULL;
    gDeclaredTypeCount = gDeclaredTypeCapacity = 0;
    nameIndexFree(&gDeclaredTypeIndex);
    gTypeDeclaredTwice = false;
    while (gWrongTypeCount > 0) free(gWrongTypes[--gWrongTypeCount]);
    free(gWrongTypes);
    gWrongTypes = NULL;
}

static const DeclaredTypeName *findDeclaredType(const char *name) {
    if (!name) return NULL;
    const NameIndex *index = &gDeclaredTypeIndex;
    for (int i = nameIndexNewest(index, name, strlen(name)); i >= 0; i = nameIndexOlder(index, i)) {
        if (strcasecmp(gDeclaredTypes[i].decl->token->value, name) == 0) return &gDeclaredTypes[i];
    }
    return NULL;
}

static void declareTypeName(AST *decl) {
    if (!decl->token || !decl->token->value) return;
    const DeclaredTypeName *first = findDeclaredType(decl->token->value);
    if (first) {
        const char *what = decl->left && decl->left->type == AST_RECORD_TYPE ? "class" : "type";
        const char *path = first->path == gImportingModulePath ? NULL : first->path ? first->path : gReaSourcePath;
        if (path) {
            reportReaLineError(decl->token->line, "%s '%s' is declared twice: %s:%d has it already.", what,
                               decl->token->value, path, first->decl->token->line);
        } else {
            reportReaLineError(decl->token->line, "%s '%s' is declared twice: line %d has it already.", what,
                               decl->token->value, first->decl->token->line);
        }
        pascal_semantic_error_count++;
        gTypeDeclaredTwice = true;
        return;
    }
    if (gDeclaredTypeCount >= gDeclaredTypeCapacity) {
        int capacity = gDeclaredTypeCapacity ? gDeclaredTypeCapacity * 2 : 32;
        DeclaredTypeName *types = (DeclaredTypeName *)realloc(gDeclaredTypes, (size_t)capacity * sizeof(*types));
        if (!types) {
            fprintf(stderr, "Memory allocation failure noting the types of a program.\n");
            EXIT_FAILURE_HANDLER();
        }
        gDeclaredTypes = types;
        gDeclaredTypeCapacity = capacity;
    }
    if (!nameIndexAdd(&gDeclaredTypeIndex, decl->token->value, strlen(decl->token->value))) {
        fprintf(stderr, "Memory allocation failure noting the types of a program.\n");
        EXIT_FAILURE_HANDLER();
    }
    gDeclaredTypes[gDeclaredTypeCount++] = (DeclaredTypeName){decl, gImportingModulePath};
}

/* An error about a type name, once for each line: `Foo f = new Foo();` names it twice. */
static PSCAL_THREAD_LOCAL char gLastTypeName[MAX_SYMBOL_LENGTH];
static PSCAL_THREAD_LOCAL int gLastTypeNameLine = 0;
static PSCAL_THREAD_LOCAL const char *gLastTypeNamePath = NULL;

static void reportTypeName(const Token *token, const char *before, const char *after) {
    pascal_semantic_error_count++;
    noteWrongType(token->value);
    if (token->line == gLastTypeNameLine && gImportingModulePath == gLastTypeNamePath &&
        strcasecmp(gLastTypeName, token->value) == 0) return;
    reportReaLineError(token->line, "%s'%s' %s", before, token->value, after);
    snprintf(gLastTypeName, sizeof(gLastTypeName), "%s", token->value);
    gLastTypeNameLine = token->line;
    gLastTypeNamePath = gImportingModulePath;
}

/* Notes the types of a file, before any of them is used. */
static void declareTypeNames(AST *node) {
    if (!node || astNoRoomFor(node)) return;
    if (node->type == AST_TYPE_DECL) declareTypeName(node);
    declareTypeNames(astOwnLeft(node));
    declareTypeNames(node->right);
    declareTypeNames(node->extra);
    for (int i = 0; i < node->child_count; i++) declareTypeNames(node->children[i]);
}

/* Whether a file declares the type `name`, which `int` and its like are not. */
static bool isTypeOfAFile(const char *name) {
    AST *type = lookupType(name);
    if (!type || type->token || type->type != AST_VARIABLE) return type != NULL;
    freeAST(type);
    return false;
}

/* Why the type `name` cannot be used in this file, or NULL if it can: a module may keep it to itself, and what the
 * program declares, whose modules are looked at first, is not there for them. */
static const char *whyOutOfReach(const char *name) {
    if (gTypeDeclaredTwice || isGenericTypeName(name)) return NULL; // if twice, this may be the second one's own module
    const DeclaredTypeName *declared = findDeclaredType(name);
    if (!declared) return gImportingModulePath && isTypeOfAFile(name) ? "is not in scope." : NULL;
    if (!declared->path || declared->path == gImportingModulePath || declared->decl->is_exported) return NULL;
    return "is not exported from its module.";
}

/* `Int x;`, `String s;`: names don't differ by case, but the words of the language do. */
static void reportNoSuchType(const Token *token) {
    static const char *const kTypeWords[] = {
        "int", "int64", "int32", "int16", "int8", "uint64", "uint32", "uint16", "uint8", "byte", "word", "float",
        "double", "float32", "char", "str", "string", "text", "mstream", "bool", "void",
    };
    char why[96] = "is not in scope.";
    for (size_t i = 0; i < sizeof(kTypeWords) / sizeof(kTypeWords[0]); i++) {
        if (strcasecmp(token->value, kTypeWords[i]) != 0) continue;
        snprintf(why, sizeof(why), "is not in scope: the language's own types are in lower case, '%s'.", kTypeWords[i]);
    }
    reportTypeName(token, "type ", why);
}

/* A type's name: there must be such a type, and one of a class becomes the class's own name. */
static void settleTypeReference(AST *type, bool quiet) {
    if (!type->token || !type->token->value) return;
    if (isGenericTypeName(type->token->value)) return;
    const char *why = quiet ? NULL : whyOutOfReach(type->token->value);
    if (why) {
        reportTypeName(type->token, "type ", why);
        return;
    }
    const char *cls;
    bool known;
    AST *meaning = meaningOfType(type, &cls, &known);
    const DeclaredTypeName *declared = findDeclaredType(type->token->value);
    if (declared && declared->decl->extra) {
        if (!quiet) reportTypeName(type->token, "type ", "has type parameters, and those cannot be given yet: "
                                                         "name the type itself instead.");
    } else if (!known && cls && strcasecmp(cls, type->token->value) != 0) {
        if (!quiet) pascal_semantic_error_count++; // an alias of something unknown: said where it is declared
    } else if (!known || (!cls && !isTypeOfAFile(type->token->value))) {
        if (!quiet) reportNoSuchType(type->token);
    } else if (type->child_count > 0) {
        if (!quiet) reportTypeName(type->token, "type ", "has no type parameters.");
    } else if (cls) {
        if (strcasecmp(cls, type->token->value) != 0) setTokenText(type->token, cls);
    } else if (meaning) {
        setTypeAST(type, meaning->var_type);
    }
}

/* The type of a variable, a result or an element. The parser takes each name for that of a class, whose
 * objects are pointers; for an alias of another type there is no pointer. */
static AST *settledValueType(AST *type, bool quiet) {
    AST *name = type && type->type == AST_POINTER_TYPE ? type->right : type;
    if (!name || name->type != AST_TYPE_REFERENCE || !name->token || !name->token->value) return type;
    if (isGenericTypeName(name->token->value)) return type;
    const char *cls;
    bool known;
    meaningOfType(name, &cls, &known);
    settleTypeReference(name, quiet);
    if (!known) return type;
    if (cls && type == name) {
        setTypeAST(name, TYPE_RECORD);
        type = newASTNode(AST_POINTER_TYPE, NULL);
        setTypeAST(type, TYPE_POINTER);
        setRight(type, name);
    } else if (!cls && type != name) {
        type->right = NULL;
        freeAST(type);
        type = name;
        type->parent = NULL;
    }
    return type;
}

/* The type of a variable and so on, which settledValueType() has seen with it. */
static bool isTypeOfValue(const AST *type) {
    const AST *of = type->parent;
    return of && of->right == type &&
           (of->type == AST_VAR_DECL || of->type == AST_FUNCTION_DECL || of->type == AST_ARRAY_TYPE);
}

static bool openTypeParameters(AST *node) {
    AST *params = node->type == AST_FUNCTION_DECL || node->type == AST_PROCEDURE_DECL ? node->left
                : node->type == AST_TYPE_DECL ? node->extra : NULL;
    if (!params || params->type != AST_COMPOUND) return false;
    pushGenericFrame();
    for (int i = 0; i < params->child_count; i++) {
        const AST *param = params->children[i];
        if (param && param->token && param->token->value) addGenericTypeName(param->token->value);
    }
    return true;
}

static void settleTypes(AST *node, bool quiet) {
    if (!node || astNoRoomFor(node)) return;
    bool framed = openTypeParameters(node);
    AST *settled;
    switch (node->type) {
        case AST_VAR_DECL:
        case AST_FUNCTION_DECL:
        case AST_ARRAY_TYPE:
            settled = settledValueType(node->right, quiet);
            if (settled != node->right) setRight(node, settled);
            if (settled && settled->type == AST_TYPE_REFERENCE && node->type != AST_ARRAY_TYPE) {
                setTypeAST(node, settled->var_type);
            } else if (settled && settled->type == AST_POINTER_TYPE && node->type != AST_ARRAY_TYPE) {
                setTypeAST(node, TYPE_POINTER);
            }
            for (int i = 0; node->type == AST_VAR_DECL && i < node->child_count; i++) {
                if (node->children[i] && node->children[i]->type == AST_VARIABLE) {
                    setTypeAST(node->children[i], node->var_type);
                }
            }
            break;
        case AST_TYPE_REFERENCE:
            // The class that another extends is for linkParents() to find
            if (isTypeOfValue(node) || (node->parent && (node->parent->type == AST_RECORD_TYPE ||
                (node->parent->type == AST_POINTER_TYPE && isTypeOfValue(node->parent))))) break;
            settleTypeReference(node, quiet);
            break;
        case AST_RECORD_TYPE:
            if (node->extra && node->extra->token && node->extra->token->value) {
                AST named = {.type = AST_TYPE_REFERENCE, .token = node->extra->token};
                const char *cls;
                bool known;
                meaningOfType(&named, &cls, &known);
                const char *why = quiet ? NULL : whyOutOfReach(node->extra->token->value);
                if (why) reportTypeName(node->extra->token, "class ", why);
                if (known && cls && strcasecmp(cls, node->extra->token->value) != 0) setTokenText(node->extra->token, cls);
            }
            break;
        case AST_NEW:
            if (node->token && node->token->value) {
                AST named = {.type = AST_TYPE_REFERENCE, .token = node->token};
                const char *cls;
                bool known;
                meaningOfType(&named, &cls, &known);
                const char *why = quiet ? NULL : whyOutOfReach(node->token->value);
                if (why) {
                    reportTypeName(node->token, "class ", why);
                } else if (!known && !isGenericTypeName(node->token->value)) {
                    reportTypeName(node->token, "class ", "is not in scope.");
                } else if (!known || !cls) {
                    reportTypeName(node->token, "", "is not a class: 'new' makes objects of classes only.");
                } else if (strcasecmp(cls, node->token->value) != 0) {
                    setTokenText(node->token, cls);
                }
            }
            break;
        case AST_TYPE_DECL:
            if (node->left && node->left->type == AST_RECORD_TYPE && node->token && node->token->value) {
                AST *copy = lookupType(node->token->value);
                if (copy && copy != node->left && copy->type == AST_RECORD_TYPE) settleTypes(copy, true);
            }
            break;
        default:
            break;
    }
    settleTypes(astOwnLeft(node), quiet);
    settleTypes(node->right, quiet);
    settleTypes(node->extra, quiet);
    for (int i = 0; i < node->child_count; i++) settleTypes(node->children[i], quiet);
    if (framed) popGenericFrame();
}

/* The table of functions keeps a copy of each, from which a call takes the types, and which is compiled
 * when the call comes first. */
static void refreshRoutineCopies(AST *node, HashTable *table, const char *module) {
    if (!node || astNoRoomFor(node)) return;
    if (node->type == AST_MODULE && node->token) module = node->token->value;
    if (node->type == AST_FUNCTION_DECL || node->type == AST_PROCEDURE_DECL) {
        const char *name = node->token ? node->token->value : NULL;
        if (table && name && !strchr(name, '.')) {
            char *qualified = module ? makeQualifiedName(module, name) : NULL;
            Symbol *sym = hashTableLookup(table, qualified ? qualified : name);
            if (sym && !sym->is_alias && sym->type_def &&
                !(node->is_forward_decl && !sym->type_def->is_forward_decl)) {
                freeAST(sym->type_def);
                sym->type_def = copyAST(node);
                if (node->type == AST_FUNCTION_DECL) sym->type = node->var_type;
            }
            free(qualified);
        }
        table = (HashTable *)node->symbol_table;
        module = NULL;
    }
    refreshRoutineCopies(astOwnLeft(node), table, module);
    refreshRoutineCopies(node->right, table, module);
    refreshRoutineCopies(node->extra, table, module);
    for (int i = 0; i < node->child_count; i++) refreshRoutineCopies(node->children[i], table, module);
}

static int declarationLine(AST *decl);

static AST *findEnclosingCompound(AST *node);

static AST *findVarDeclAnywhere(AST *node, const char *ident, int referenceLine) {
    if (!node || astNoRoomFor(node) || !ident) return NULL;
    if (node->type == AST_VAR_DECL) {
        for (int j = 0; j < node->child_count; j++) {
            AST *nameNode = node->children[j];
            if (!nameNode) continue;
            if (nameNode->type == AST_VARIABLE && nameNode->token &&
                strcasecmp(nameNode->token->value, ident) == 0) {
                int declLine = declarationLine(node);
                if (referenceLine <= 0 || declLine <= 0 || declLine <= referenceLine) {
                    return node;
                }
            } else if (nameNode->type == AST_ASSIGN && nameNode->left &&
                       nameNode->left->type == AST_VARIABLE &&
                       nameNode->left->token &&
                       strcasecmp(nameNode->left->token->value, ident) == 0) {
                int declLine = declarationLine(node);
                if (referenceLine <= 0 || declLine <= 0 || declLine <= referenceLine) {
                    return node;
                }
            }
        }
    } else if (node->type == AST_CONST_DECL && node->token &&
               strcasecmp(node->token->value, ident) == 0) {
        int declLine = declarationLine(node);
        if (referenceLine <= 0 || declLine <= 0 || declLine <= referenceLine) {
            return node;
        }
    }
    AST *res = findVarDeclAnywhere(astOwnLeft(node), ident, referenceLine);
    if (res) return res;
    res = findVarDeclAnywhere(node->right, ident, referenceLine);
    if (res) return res;
    res = findVarDeclAnywhere(node->extra, ident, referenceLine);
    if (res) return res;
    for (int i = 0; i < node->child_count; i++) {
        res = findVarDeclAnywhere(node->children[i], ident, referenceLine);
        if (res) return res;
    }
    return NULL;
}

static bool isDeclarationCompound(AST *node) {
    if (!node || astNoRoomFor(node) || node->type != AST_COMPOUND || node->i_val != 1) return false;
    bool hasChild = false;
    for (int i = 0; i < node->child_count; i++) {
        AST *child = node->children[i];
        if (!child) continue;
        hasChild = true;
        if (child->type == AST_VAR_DECL || child->type == AST_CONST_DECL) {
            continue;
        }
        if (child->type == AST_COMPOUND && isDeclarationCompound(child)) {
            continue;
        }
        return false;
    }
    return hasChild;
}

static void flattenDeclarationCompounds(AST *node) {
    if (!node || astNoRoomFor(node)) return;
    flattenDeclarationCompounds(astOwnLeft(node));
    flattenDeclarationCompounds(node->right);
    flattenDeclarationCompounds(node->extra);
    for (int i = 0; i < node->child_count; i++) {
        flattenDeclarationCompounds(node->children[i]);
    }

    if (!node->children || node->child_count <= 0) {
        return;
    }

    bool hasFlattenable = false;
    for (int i = 0; i < node->child_count; i++) {
        AST *child = node->children[i];
        if (child && child->type == AST_COMPOUND && isDeclarationCompound(child)) {
            hasFlattenable = true;
            break;
        }
    }
    if (!hasFlattenable) {
        return;
    }

    int newCount = 0;
    for (int i = 0; i < node->child_count; i++) {
        AST *child = node->children[i];
        if (!child) continue;
        if (child->type == AST_COMPOUND && isDeclarationCompound(child)) {
            for (int j = 0; j < child->child_count; j++) {
                if (child->children[j]) {
                    newCount++;
                }
            }
        } else {
            newCount++;
        }
    }

    AST **flattened = (AST **)malloc((size_t)newCount * sizeof(AST *));
    if (!flattened) {
        fprintf(stderr, "Memory allocation failure while flattening declaration groups.\n");
        EXIT_FAILURE_HANDLER();
    }

    int outIndex = 0;
    for (int i = 0; i < node->child_count; i++) {
        AST *child = node->children[i];
        if (!child) continue;
        if (child->type == AST_COMPOUND && isDeclarationCompound(child)) {
            for (int j = 0; j < child->child_count; j++) {
                AST *grand = child->children[j];
                if (!grand) continue;
                child->children[j] = NULL;
                grand->parent = node;
                flattened[outIndex++] = grand;
            }
            free(child->children);
            child->children = NULL;
            child->child_count = 0;
            child->child_capacity = 0;
            child->left = child->right = child->extra = NULL;
            child->parent = NULL;
            freeAST(child);
        } else {
            flattened[outIndex++] = child;
        }
    }

    free(node->children);
    node->children = flattened;
    node->child_count = outIndex;
    node->child_capacity = outIndex;
    astListChanged(node);
}

static AST *findDeclInCompound(AST *node, const char *ident, int referenceLine) {
    if (!node || astNoRoomFor(node) || !ident) return NULL;
    if (node->type == AST_VAR_DECL) {
        for (int childIdx = 0; childIdx < node->child_count; childIdx++) {
            AST *varNode = node->children[childIdx];
            if (!varNode || !varNode->token || !varNode->token->value) continue;
            if (strcasecmp(varNode->token->value, ident) == 0) {
                int declLine = declarationLine(node);
                if (referenceLine <= 0 || declLine <= 0 || declLine <= referenceLine) {
                    return node;
                }
            }
        }
        return NULL;
    }
    if (node->type == AST_CONST_DECL) {
        if (node->token && node->token->value &&
            strcasecmp(node->token->value, ident) == 0) {
            int declLine = declarationLine(node);
            if (referenceLine <= 0 || declLine <= 0 || declLine <= referenceLine) {
                return node;
            }
        }
        return NULL;
    }
    if (node->type == AST_COMPOUND && isDeclarationCompound(node)) {
        for (int i = 0; i < node->child_count; i++) {
            AST *child = node->children[i];
            AST *found = findDeclInCompound(child, ident, referenceLine);
            if (found) return found;
        }
    }
    return NULL;
}

static bool reaNodeIsDescendant(AST *ancestor, AST *node) {
    AST *cursor = node;

    while (cursor) {
        if (cursor == ancestor) {
            return true;
        }
        cursor = cursor->parent;
    }
    return false;
}

static bool isSelfInitializingDeclarationUse(AST *decl, AST *useNode) {
    if (!decl || !useNode) {
        return false;
    }
    if (decl->type == AST_VAR_DECL) {
        return decl->left && reaNodeIsDescendant(decl->left, useNode);
    }
    if (decl->type == AST_CONST_DECL) {
        return decl->left && reaNodeIsDescendant(decl->left, useNode);
    }
    return false;
}

static PSCAL_THREAD_LOCAL ClosureCaptureRegistry gClosureRegistry;
static PSCAL_THREAD_LOCAL bool gClosureRegistryInitialized = false;

static void ensureClosureRegistry(void) {
    if (!gClosureRegistryInitialized) {
        closureRegistryInit(&gClosureRegistry);
        gClosureRegistryInitialized = true;
    }
}

static void resetClosureRegistry(void) {
    ensureClosureRegistry();
    closureRegistryReset(&gClosureRegistry);
}

static void forgetRoutines(void);

static void destroyClosureRegistry(void) {
    forgetRoutines();
    if (!gClosureRegistryInitialized) {
        return;
    }
    closureRegistryDestroy(&gClosureRegistry);
    gClosureRegistryInitialized = false;
}

static void recordClosureCapture(AST *func, bool captures) {
    if (!func) {
        return;
    }
    ensureClosureRegistry();
    closureRegistryRecord(&gClosureRegistry, func, captures, NULL, 0, false);
}

static bool closureCapturesOuterScope(AST *func) {
    if (!gClosureRegistryInitialized || !func) {
        return false;
    }
    return closureRegistryCaptures(&gClosureRegistry, func);
}

static AST *findEnclosingFunction(AST *node) {
    if (!node) return NULL;
    AST *curr = node->parent;
    while (curr) {
        if (curr->type == AST_FUNCTION_DECL || curr->type == AST_PROCEDURE_DECL) {
            return curr;
        }
        curr = curr->parent;
    }
    return NULL;
}

static AST *getFunctionBody(AST *func) {
    if (!func) return NULL;
    if (func->type == AST_FUNCTION_DECL) {
        return func->extra;
    }
    if (func->type == AST_PROCEDURE_DECL) {
        return func->right;
    }
    return NULL;
}

static AST *findEnclosingCompound(AST *node) {
    while (node && node->type != AST_COMPOUND) {
        node = node->parent;
    }
    return node;
}

static int declarationLine(AST *decl) {
    if (!decl) return 0;
    if (decl->token) {
        return decl->token->line;
    }
    if (decl->child_count > 0 && decl->children) {
        for (int i = 0; i < decl->child_count; i++) {
            AST *child = decl->children[i];
            if (!child) continue;
            if (child->token) return child->token->line;
            if (child->left && child->left->token) return child->left->token->line;
            if (child->right && child->right->token) return child->right->token->line;
        }
    }
    if (decl->left && decl->left->token) return decl->left->token->line;
    if (decl->right && decl->right->token) return decl->right->token->line;
    return 0;
}

static bool functionCapturesOuterVisitor(AST *node, AST *func) {
    if (!node || astNoRoomFor(node) || !func) return false;
    if (node->type == AST_FUNCTION_DECL || node->type == AST_PROCEDURE_DECL) {
        return false; /* Nested function handled separately */
    }

    if (node->type == AST_VARIABLE && node->token && node->token->value) {
        const char *name = node->token->value;
        if (strcasecmp(name, "myself") != 0 && strcasecmp(name, "my") != 0) {
            AST *decl = findStaticDeclarationInAST(name, node, gProgramRoot);
            if (decl && (decl->type == AST_VAR_DECL || decl->type == AST_CONST_DECL)) {
                AST *owner = findEnclosingFunction(decl);
                if (owner && owner != func) {
                    return true;
                }
            }
        }
    }

    if (node->left && functionCapturesOuterVisitor(astOwnLeft(node), func)) return true;
    if (node->right && functionCapturesOuterVisitor(node->right, func)) return true;
    if (node->extra && functionCapturesOuterVisitor(node->extra, func)) return true;
    for (int i = 0; i < node->child_count; i++) {
        if (functionCapturesOuterVisitor(node->children[i], func)) return true;
    }
    return false;
}

static bool functionCapturesOuter(AST *func) {
    AST *body = getFunctionBody(func);
    if (!body) return false;
    return functionCapturesOuterVisitor(body, func);
}

static void analyzeClosureCaptures(AST *node) {
    if (!node || astNoRoomFor(node)) return;
    if (node->type == AST_FUNCTION_DECL || node->type == AST_PROCEDURE_DECL) {
        bool captures = functionCapturesOuter(node);
        recordClosureCapture(node, captures);
    }
    if (node->left) analyzeClosureCaptures(astOwnLeft(node));
    if (node->right) analyzeClosureCaptures(node->right);
    if (node->extra) analyzeClosureCaptures(node->extra);
    for (int i = 0; i < node->child_count; i++) {
        analyzeClosureCaptures(node->children[i]);
    }
}

/* The routines in one tree, in the order of a walk through it. The checks of a body's calls ask for the same body each
 * time, and walking it for each of them took a time that grew with the square of its size. */
static PSCAL_THREAD_LOCAL struct {
    AST *tree;
    unsigned changes; /* astRoutineChanges() when the list was made */
    AST **routines;
    int count, capacity;
} gRoutinesOf;

static void forgetRoutines(void) {
    free(gRoutinesOf.routines);
    memset(&gRoutinesOf, 0, sizeof(gRoutinesOf));
}

static bool listRoutines(AST *node) {
    if (!node || astNoRoomFor(node)) return true;
    if ((node->type == AST_FUNCTION_DECL || node->type == AST_PROCEDURE_DECL) && node->token && node->token->value) {
        if (gRoutinesOf.count == gRoutinesOf.capacity) {
            int capacity = gRoutinesOf.capacity ? gRoutinesOf.capacity * 2 : 16;
            AST **grown = realloc(gRoutinesOf.routines, (size_t)capacity * sizeof(AST *));
            if (!grown) return false;
            gRoutinesOf.routines = grown;
            gRoutinesOf.capacity = capacity;
        }
        gRoutinesOf.routines[gRoutinesOf.count++] = node;
    }
    if (!listRoutines(astOwnLeft(node)) || !listRoutines(node->right) || !listRoutines(node->extra)) return false;
    for (int i = 0; i < node->child_count; i++) {
        if (!listRoutines(node->children[i])) return false;
    }
    return true;
}

static AST *findFunctionInSubtree(AST *node, const char *name) {
    if (!node || !name) return NULL;
    bool known = gRoutinesOf.tree == node && gRoutinesOf.changes == astRoutineChanges();
#ifdef PSCAL_CHECK_DECL_INDEX
    if (known) {
        int count = gRoutinesOf.count;
        gRoutinesOf.count = 0;
        listRoutines(node);
        if (gRoutinesOf.count != count) abort();
    }
#endif
    if (!known) {
        gRoutinesOf.tree = node;
        gRoutinesOf.changes = astRoutineChanges();
        gRoutinesOf.count = 0;
        if (!listRoutines(node)) gRoutinesOf.tree = NULL;
    }
    for (int i = 0; i < gRoutinesOf.count; i++) {
        AST *routine = gRoutinesOf.routines[i];
        if (routine->token && routine->token->value && strcasecmp(routine->token->value, name) == 0) return routine;
    }
    return NULL;
}

static char *lowerDup(const char *s) {
    if (!s) return NULL;
    size_t len = strlen(s);
    char *r = (char *)malloc(len + 1);
    if (!r) return NULL;
    for (size_t i = 0; i < len; i++) r[i] = (char)tolower((unsigned char)s[i]);
    r[len] = '\0';
    return r;
}

static void lowerCopy(const char *s, char *buf) {
    size_t i = 0;
    if (!s) { buf[0] = '\0'; return; }
    for (; s[i] && i < MAX_SYMBOL_LENGTH - 1; i++) {
        buf[i] = (char)tolower((unsigned char)s[i]);
    }
    buf[i] = '\0';
}

static HashTable *ensureProcedureTable(void) {
    if (!procedure_table) {
        procedure_table = createHashTable();
        current_procedure_table = procedure_table;
    } else if (!current_procedure_table) {
        current_procedure_table = procedure_table;
    }
    return procedure_table;
}

static void ensureReaSymbolTables(void) {
    if (!globalSymbols) {
        globalSymbols = createHashTable();
    }
    if (!constGlobalSymbols) {
        constGlobalSymbols = createHashTable();
    }
    ensureProcedureTable();
}

static HashTable *ensureClassMethods(ClassInfo *ci) {
    if (!ci) return NULL;
    if (!ci->methods) {
        ci->methods = createHashTable();
    }
    return ci->methods;
}

static ClassInfo *lookupClass(const char *name) {
    if (!class_table || !name) return NULL;
    char lower[MAX_SYMBOL_LENGTH];
    lowerCopy(name, lower);
    Symbol *sym = hashTableLookup(class_table, lower);
    if (!sym || !sym->value) return NULL;
    ClassInfo *ci = PSCAL_VALUE_PTR(*sym->value, ClassInfo);
    if (ci) {
        ensureClassMethods(ci);
    }
    return ci;
}

static AST *getFunctionParam(AST *func, int index) {
    if (!func) return NULL;
    int running = 0;
    for (int i = 0; i < func->child_count; i++) {
        AST *param = func->children[i];
        if (!param || param->type != AST_VAR_DECL) continue;
        int span = param->child_count > 0 ? param->child_count : 1;
        if (index < running + span) {
            return param;
        }
        running += span;
    }
    return NULL;
}

static bool paramIsImplicitSelf(AST *param) {
    if (!param || param->child_count <= 0) return false;
    AST *nameNode = param->children[0];
    if (!nameNode || !nameNode->token || !nameNode->token->value) return false;
    const char *name = nameNode->token->value;
    return (strcasecmp(name, "myself") == 0 || strcasecmp(name, "my") == 0);
}

static void insertClassInfo(ClassInfo *ci) {
    if (!class_table) class_table = createHashTable();
    if (!ci || !class_table || !ci->name) return;
    Symbol *sym = (Symbol *)calloc(1, sizeof(Symbol));
    Value *v = (Value *)calloc(1, sizeof(Value));
    if (!sym || !v) { free(sym); free(v); return; }
    sym->name = lowerDup(ci->name);
    pscalValueSetHeapPtrBits(v, ci);  /* store as pointer -- no VM-visible type tag is set on v, so this is a raw compiler-internal slot reinterpretation, never touched by AS_POINTER/freeValue */
    sym->value = v;
    hashTableInsert(class_table, sym);
}

static void freeSymbolTable(HashTable *table, bool freeTypeDefs) {
    if (!table) return;
    for (int i = 0; i < HASHTABLE_SIZE; i++) {
        Symbol *s = table->buckets[i];
        while (s) {
            Symbol *next = s->next;
            if (s->name) free(s->name);
            if (freeTypeDefs && s->type_def) freeAST(s->type_def);
            if (s->value) free(s->value);
            free(s);
            s = next;
        }
    }
    free(table);
}

static void freeClassTable(void) {
    if (!class_table) return;
    for (int i = 0; i < HASHTABLE_SIZE; i++) {
        Symbol *s = class_table->buckets[i];
        while (s) {
            Symbol *next = s->next;
            ClassInfo *ci = s->value ? PSCAL_VALUE_PTR(*s->value, ClassInfo) : NULL;
            if (ci) {
                if (ci->fields) {
                    /* Field type_defs reference the original AST; do not free them here */
                    freeSymbolTable(ci->fields, false);
                }
                if (ci->methods) freeSymbolTable(ci->methods, false);
                free(ci->parent_name);
                free(ci->name);
                free(ci);
            }
            if (s->value) free(s->value);
            if (s->name) free(s->name);
            free(s);
            s = next;
        }
    }
    free(class_table);
    class_table = NULL;
}

#define ANCESTORS_UNKNOWN (-1)
#define ANCESTORS_ON_WALK (-2)

/* ------------------------------------------------------------------------- */
/*  Class and method collection                                             */
/* ------------------------------------------------------------------------- */

/* What is wrong with a class. Aether reports such things before they get here. */
static void reportClassError(int line, const char *format, const char *a, const char *b) {
    if (frontendIsAether()) {
        fprintf(stderr, format, a, b);
        fputc('\n', stderr);
    } else {
        reportReaLineError(line, format, a, b);
    }
    pascal_semantic_error_count++;
}

static void collectClasses(AST *node) {
    if (!node || astNoRoomFor(node)) return;
    if (node->type == AST_TYPE_DECL && node->left && node->left->type == AST_RECORD_TYPE && node->token && node->token->value) {
        ClassInfo *ci = (ClassInfo *)calloc(1, sizeof(ClassInfo));
        if (!ci) return;
        ci->name = strdup(node->token->value);
        ci->line = node->token->line;
        ci->path = gImportingModulePath;
        ci->ancestors = ANCESTORS_UNKNOWN;
        if (node->left->extra && node->left->extra->token && node->left->extra->token->value) {
            ci->parent_name = strdup(node->left->extra->token->value);
        }
        ci->fields = createHashTable();
        ci->methods = createHashTable();
        /* Gather fields and constants */
        for (int i = 0; i < node->left->child_count; i++) {
            AST *field = node->left->children[i];
            if (!field) continue;
            const char *fname = NULL;
            AST *ftype = NULL;
            if (field->type == AST_VAR_DECL) {
                AST *var = field->child_count > 0 ? field->children[0] : NULL;
                if (!var || !var->token || !var->token->value) continue;
                fname = var->token->value;
                ftype = field->right;
            } else if (field->type == AST_CONST_DECL) {
                if (!field->token || !field->token->value) continue;
                fname = field->token->value;
                /* For const declarations, ftype may appear on the right or, if omitted,
                   the value's node carries the type information. */
                ftype = field->right ? field->right : (field->left ? field->left : NULL);
            } else {
                continue;
            }
            char *lname = lowerDup(fname);
            if (!lname) continue;
            if (hashTableLookup(ci->fields, lname)) {
                reportClassError(declarationLine(field), "Duplicate field '%s' in class '%s'", fname, ci->name);
                free(lname);
                continue;
            }
            Symbol *sym = (Symbol *)calloc(1, sizeof(Symbol));
            if (!sym) { free(lname); continue; }
            sym->name = lname;
            /*
             * Store a reference to the original AST node rather than a deep copy.
             * copyAST would duplicate pointers to tokens, and freeing the copied
             * tree would free those tokens while the original AST still needs
             * them, leading to double-free or use-after-free errors.
             */
            sym->type_def = ftype;
            if (field->type == AST_CONST_DECL) {
                sym->is_const = true;
                if (field->left) {
                    Value v = evaluateConstantDeclaration(field->left, field->right ? field->right->var_type : TYPE_UNKNOWN);
                    if (VALUE_TYPE(v) != TYPE_VOID && VALUE_TYPE(v) != TYPE_UNKNOWN) {
                        Value *vp = (Value *)calloc(1, sizeof(Value));
                        if (vp) {
                            *vp = v; /* shallow copy; safe for numeric types */
                            sym->value = vp;
                            sym->type = VALUE_TYPE(v);
                        }
                    }
                }
            }
            hashTableInsert(ci->fields, sym);
        }
        insertClassInfo(ci);
    }
    if (node->left) collectClasses(astOwnLeft(node));
    if (node->right) collectClasses(node->right);
    if (node->extra) collectClasses(node->extra);
    for (int i = 0; i < node->child_count; i++) {
        collectClasses(node->children[i]);
    }
}

static void ensureConstructorAliasForClass(const char *cls, Symbol *target) {
    if (!cls || !target || !procedure_table) return;

    char classLower[MAX_SYMBOL_LENGTH];
    lowerCopy(cls, classLower);

    Symbol *existing = hashTableLookup(procedure_table, classLower);
    if (existing) {
        if (existing->is_alias && existing->real_symbol == target) {
            return;
        }
        /* Publishing the constructor under the bare class name is a convenience,
         * not a claim on the name. Rea identifiers are case-insensitive, so a real
         * free function `void widget(...)` occupies the very entry `class Widget`
         * wants; rewriting it into an alias would delete that function's own
         * registration and make every `widget(...)` call site dispatch to the
         * constructor instead. Leave a non-alias entry alone -- pscal-core's
         * resolveConstructorCallName() consults the dotted `Class.Class` name when
         * the bare one is occupied, so `new Widget(...)` still finds this ctor.
         * (ensureProcedureAlias() in pscal-core core/cache.c declines for the same
         * reason; this is that rule applied to the compile-time path.) */
        if (!existing->is_alias) {
            return;
        }
        if (existing->type_def && existing->type_def != target->type_def) {
            freeAST(existing->type_def);
        }
        existing->is_alias = true;
        existing->real_symbol = target;
        existing->type = target->type;
        existing->type_def = target->type_def ? copyAST(target->type_def) : NULL;
        return;
    }

    Symbol *alias = (Symbol *)calloc(1, sizeof(Symbol));
    if (!alias) return;
    alias->name = strdup(classLower);
    if (!alias->name) {
        free(alias);
        return;
    }
    alias->is_alias = true;
    alias->real_symbol = target;
    alias->type = target->type;
    alias->type_def = target->type_def ? copyAST(target->type_def) : NULL;
    hashTableInsert(procedure_table, alias);
}

static bool isSelfLikeName(const char *name) {
    if (!name) return false;
    return strcasecmp(name, "self") == 0 ||
           strcasecmp(name, "myself") == 0 ||
           strcasecmp(name, "my") == 0;
}

static void ensureSelfParam(AST *node, const char *cls) {
    if (!node || !cls) return;
    bool hasSelf = false;
    if (node->child_count > 0) {
        AST *param = node->children[0];
        if (param && param->type == AST_VAR_DECL) {
            AST *declVar = (param->child_count > 0) ? param->children[0] : NULL;
            const char *declName = (declVar && declVar->token) ? declVar->token->value : NULL;
            AST *ptype = param->right;
            while (ptype && (ptype->type == AST_POINTER_TYPE || ptype->type == AST_ARRAY_TYPE)) {
                ptype = ptype->right;
            }
            if (ptype && ptype->type == AST_TYPE_REFERENCE && ptype->token && ptype->token->value &&
                strcasecmp(ptype->token->value, cls) == 0 &&
                isSelfLikeName(declName)) {
                hasSelf = true;
                if (declVar && declVar->token &&
                    declVar->token->value &&
                    strcasecmp(declVar->token->value, "myself") != 0) {
                    free(declVar->token->value);
                    declVar->token->value = strdup("myself");
                    if (declVar->token->value) {
                        declVar->token->length = strlen(declVar->token->value);
                    }
                }
            }
        }
    }
    if (hasSelf) return;

    Token *selfTok = newToken(TOKEN_IDENTIFIER, "myself", node->token ? node->token->line : 0, 0);
    Token *clsTok = newToken(TOKEN_IDENTIFIER, cls, node->token ? node->token->line : 0, 0);
    AST *typeRef = newASTNode(AST_TYPE_REFERENCE, clsTok);
    setTypeAST(typeRef, TYPE_RECORD);
    AST *ptrType = newASTNode(AST_POINTER_TYPE, NULL);
    setRight(ptrType, typeRef);
    setTypeAST(ptrType, TYPE_POINTER);
    AST *varDecl = newASTNode(AST_VAR_DECL, selfTok);
    setRight(varDecl, ptrType);
    setTypeAST(varDecl, TYPE_POINTER);

    addChild(node, NULL);
    for (int i = node->child_count - 1; i > 0; i--) {
        node->children[i] = node->children[i - 1];
        if (node->children[i]) node->children[i]->parent = node;
    }
    node->children[0] = varDecl;
    varDecl->parent = node;
    astListChanged(node);
}

static void collectMethods(AST *node) {
    if (!node || astNoRoomFor(node)) return;
    HashTable *procTable = ensureProcedureTable();
    (void)procTable;
    if ((node->type == AST_FUNCTION_DECL || node->type == AST_PROCEDURE_DECL) && node->token && node->token->value) {
        const char *fullname = node->token->value;
        const char *us = strchr(fullname, '.');
        if (us) {
            size_t cls_len = (size_t)(us - fullname);
            char *cls = (char *)malloc(cls_len + 1);
            if (cls) {
                memcpy(cls, fullname, cls_len);
                cls[cls_len] = '\0';
                const char *mname = us + 1;
                ClassInfo *ci = lookupClass(cls);
                if (!ci) {
                    reportClassError(node->token->line, "Method '%s' defined for unknown class '%s'", mname, cls);
                } else {
                    HashTable *methods = ensureClassMethods(ci);
                    if (!methods) {
                        free(cls);
                        goto recurse;
                    }
                    ensureSelfParam(node, cls);
                    char *lname = lowerDup(mname);
                    if (!lname) {
                        free(cls);
                        goto recurse; /* continue traversal */
                    }
                    if (hashTableLookup(methods, lname)) {
                        reportClassError(node->token->line, "Duplicate method '%s' in class '%s'", mname, cls);
                        free(lname);
                    } else {
                        Symbol *sym = (Symbol *)calloc(1, sizeof(Symbol));
                        Value *v = (Value *)calloc(1, sizeof(Value));
                        if (sym && v) {
                            sym->name = lname;
                            pscalValueSetHeapPtrBits(v, node);  /* raw compiler-internal slot reinterpretation, see insertClassInfo's comment */
                            sym->value = v;
                            sym->type_def = node; /* reference for signature */
                            hashTableInsert(methods, sym);
                            char lowerName[MAX_SYMBOL_LENGTH];
                            lowerCopy(fullname, lowerName);
                            Symbol *existing = lookupProcedure(lowerName);
                            if (!existing) {
                                Symbol *ps = (Symbol *)calloc(1, sizeof(Symbol));
                                if (ps) {
                                    ps->name = strdup(lowerName);
                                    ps->type_def = copyAST(node);
                                    hashTableInsert(procedure_table, ps);
                                    existing = ps;
                                }
                            } else {
                                if (existing->value && existing->type_def && existing->type_def != node) {
                                    freeAST(existing->type_def);
                                }
                                existing->type_def = copyAST(node);
                            }
                            if (existing) {
                                Value *pv = existing->value;
                                if (!pv) {
                                    pv = (Value *)calloc(1, sizeof(Value));
                                    existing->value = pv;
                                }
                                if (pv) {
                                    pv->type = TYPE_POINTER;
                                    PointerObj *po = pscalPointerObjCreate();
                                    pscalValueSetHeapPtrBits(pv, po);
                                    po->address = (Value *)node;
                                }
                                existing->real_symbol = sym;
                                if (mname && cls && strcasecmp(mname, cls) == 0) {
                                    ensureConstructorAliasForClass(cls, existing);
                                }
                            }
                        } else {
                            free(sym); free(v); free(lname);
                        }
                    }
                }
                free(cls);
            }
        } else if (frontendIsAether() && node->parent && node->parent->type == AST_COMPOUND) {
            /* Handle un-mangled methods; examine first parameter for class type */
            AST *param = (node->child_count > 0) ? node->children[0] : NULL;
            if (!param) {
                /* Some parsers emit an explicit 'myself' VAR_DECL as a sibling
                 * preceding the procedure declaration instead of a child.  If we
                 * detect that pattern, adopt the VAR_DECL as the method's first
                 * parameter so method collection and later argument checks work
                 * as expected.
                 */
                AST *parent = node->parent;
                for (int i = 0; i < parent->child_count; i++) {
                    if (parent->children[i] != node) continue;
                    for (int j = i - 1; j >= 0; j--) {
                        AST *prev = parent->children[j];
                        if (!prev || prev->type != AST_VAR_DECL) continue;
                        AST *decl_var = (prev->child_count > 0) ? prev->children[0] : NULL;
                        const char *decl_name = (decl_var && decl_var->token) ? decl_var->token->value : NULL;
                        if (!decl_name || strcasecmp(decl_name, "myself") != 0) continue;

                        addChild(node, prev);
                        for (int k = j; k < parent->child_count - 1; k++) {
                            parent->children[k] = parent->children[k + 1];
                        }
                        parent->child_count--;
                        astListChanged(parent);
                        param = node->children[0];
                        break;
                    }
                    break;
                }
            }
            if (param && param->type == AST_VAR_DECL) {
                AST *declVar = (param->child_count > 0) ? param->children[0] : NULL;
                const char *declName = (declVar && declVar->token) ? declVar->token->value : NULL;
                AST *ptype = param->right;
                while (ptype && (ptype->type == AST_POINTER_TYPE || ptype->type == AST_ARRAY_TYPE)) {
                    ptype = ptype->right;
                }
                if (ptype && ptype->type == AST_TYPE_REFERENCE && ptype->token && ptype->token->value &&
                    isSelfLikeName(declName)) {
                    const char *cls = ptype->token->value;
                    ClassInfo *ci = lookupClass(cls);
                    if (ci) {
                        HashTable *methods = ensureClassMethods(ci);
                        if (!methods) {
                            goto recurse;
                        }
                        size_t ln = strlen(cls) + 1 + strlen(fullname) + 1;
                        char *mangled = (char *)malloc(ln);
                        if (mangled) {
                            snprintf(mangled, ln, "%s.%s", cls, fullname);
                            free(node->token->value);
                            node->token->value = mangled;
                            node->token->length = strlen(mangled);
                            fullname = node->token->value;
                        }
                        ensureSelfParam(node, cls);
                        char *lname = lowerDup(fullname + strlen(cls) + 1);
                        if (lname) {
                            if (hashTableLookup(methods, lname)) {
                                reportClassError(node->token->line, "Duplicate method '%s' in class '%s'",
                                                 fullname + strlen(cls) + 1, cls);
                                free(lname);
                            } else {
                                Symbol *sym = (Symbol *)calloc(1, sizeof(Symbol));
                                Value *v = (Value *)calloc(1, sizeof(Value));
                                if (sym && v) {
                                    sym->name = lname;
                                    pscalValueSetHeapPtrBits(v, node);  /* raw compiler-internal slot reinterpretation, see insertClassInfo's comment */
                                    sym->value = v;
                                    sym->type_def = node;
                                    hashTableInsert(methods, sym);
                                    char lowerName[MAX_SYMBOL_LENGTH];
                                    lowerCopy(fullname, lowerName);
                                    Symbol *existing = lookupProcedure(lowerName);
                                    if (!existing) {
                                        Symbol *ps = (Symbol *)calloc(1, sizeof(Symbol));
                                        if (ps) {
                                            ps->name = strdup(lowerName);
                                            /* A procedure_table symbol OWNS its type_def --
                                             * freeProcedureTable() frees it. Storing the live
                                             * program-tree node here made teardown free it
                                             * twice (once via freeAST(program), once here).
                                             * Copy, exactly as the sibling block above does. */
                                            ps->type_def = copyAST(node);
                                            /* Its parameter count now, as a module
                                             * procedure's: a call compiled before
                                             * the definition (Aether's `c.f(x)`
                                             * above `fn f(self: T, x: Int)`) read
                                             * arity 0, "expects 0 arguments, got
                                             * 2" (an Aether test campaign). */
                                            ps->arity = (uint8_t)countFunctionParams(node);
                                            hashTableInsert(procedure_table, ps);
                                            existing = ps;
                                        }
                                    } else {
                                        if (existing->value && existing->type_def &&
                                            existing->type_def != node) {
                                            freeAST(existing->type_def);
                                        }
                                        existing->type_def = copyAST(node);
                                    }
                                    // Ensure bare method name aliases to the mangled symbol
                                    if (existing) {
                                        Symbol *alias = lookupProcedure(lname);
                                        if (alias) {
                                            alias->is_alias = true;
                                            alias->real_symbol = existing;
                                        }
                                    }
                                } else {
                                    free(sym); free(v); free(lname);
                                }
                            }
                        }
                    }
                }
            }
        } else if (node->parent && node->parent->type == AST_RECORD_TYPE) {
            AST *typeDecl = node->parent;
            while (typeDecl && typeDecl->type != AST_TYPE_DECL) typeDecl = typeDecl->parent;
            const char *cls = (typeDecl && typeDecl->token) ? typeDecl->token->value : NULL;
            if (cls) {
                ClassInfo *ci = lookupClass(cls);
                if (ci) {
                    HashTable *methods = ensureClassMethods(ci);
                    if (!methods) {
                        goto recurse;
                    }
                    size_t ln = strlen(cls) + 1 + strlen(fullname) + 1;
                    char *mangled = (char *)malloc(ln);
                    if (mangled) {
                        snprintf(mangled, ln, "%s.%s", cls, fullname);
                        free(node->token->value);
                        node->token->value = mangled;
                        node->token->length = strlen(mangled);
                        fullname = node->token->value;
                    }
                    ensureSelfParam(node, cls);
                    char *lname = lowerDup(fullname + strlen(cls) + 1);
                    if (lname) {
                        if (hashTableLookup(methods, lname)) {
                            reportClassError(node->token->line, "Duplicate method '%s' in class '%s'",
                                             fullname + strlen(cls) + 1, cls);
                            free(lname);
                        } else {
                            Symbol *sym = (Symbol *)calloc(1, sizeof(Symbol));
                            Value *v = (Value *)calloc(1, sizeof(Value));
                            if (sym && v) {
                                sym->name = lname;
                                pscalValueSetHeapPtrBits(v, node);  /* raw compiler-internal slot reinterpretation, see insertClassInfo's comment */
                                sym->value = v;
                                sym->type_def = node;
                                hashTableInsert(methods, sym);
                                char lowerName[MAX_SYMBOL_LENGTH];
                                lowerCopy(fullname, lowerName);
                                Symbol *procSym = lookupProcedure(lowerName);
                                if (!procSym) {
                                    Symbol *ps = (Symbol *)calloc(1, sizeof(Symbol));
                                    if (ps) {
                                        ps->name = strdup(lowerName);
                                        /* Owned by the symbol; see the sibling blocks above. */
                                        ps->type_def = copyAST(node);
                                        hashTableInsert(procedure_table, ps);
                                        procSym = ps;
                                    }
                                }
                                if (procSym && cls && fullname) {
                                    const char *methodName = fullname + strlen(cls) + 1;
                                    if (methodName && strcasecmp(methodName, cls) == 0) {
                                        ensureConstructorAliasForClass(cls, procSym);
                                    }
                                }
                            } else {
                                free(sym);
                                free(v);
                                free(lname);
                            }
                        }
                    }
                }
            }
        }
    }
recurse:
    if (node->left) collectMethods(astOwnLeft(node));
    if (node->right) collectMethods(node->right);
    if (node->extra) collectMethods(node->extra);
    for (int i = 0; i < node->child_count; i++) collectMethods(node->children[i]);
}

static void linkParents(void) {
    if (!class_table) return;
    for (int i = 0; i < HASHTABLE_SIZE; i++) {
        Symbol *s = class_table->buckets[i];
        while (s) {
            ClassInfo *ci = s->value ? PSCAL_VALUE_PTR(*s->value, ClassInfo) : NULL;
            if (ci && ci->parent_name && !ci->parent) {
                ci->parent = lookupClass(ci->parent_name);
                if (!ci->parent && !isWrongType(ci->parent_name)) {
                    reportClassError(ci->line, "Unknown parent class '%s' for class '%s'", ci->parent_name, ci->name);
                    noteWrongType(ci->parent_name);
                }
            }
            s = s->next;
        }
    }
}

/* Everything below follows a class to its parent and on, so a class that is its own ancestor would
 * keep it going for ever, and a very long line of ancestors nearly so. Both are errors; returns false
 * when there is one. Each class is gone through once: a walk up ends at a class whose ancestors are
 * already counted. */
static bool checkAncestors(void) {
    bool ok = true;
    for (int i = 0; class_table && i < HASHTABLE_SIZE; i++) {
        for (Symbol *s = class_table->buckets[i]; s; s = s->next) {
            ClassInfo *first = s->value ? PSCAL_VALUE_PTR(*s->value, ClassInfo) : NULL;
            ClassInfo *up = first, *last = NULL;
            int count = -1;
            for (; up && up->ancestors == ANCESTORS_UNKNOWN; last = up, up = up->parent) {
                up->ancestors = ANCESTORS_ON_WALK;
                count++;
            }
            if (up && up->ancestors == ANCESTORS_ON_WALK) {
                if (last == up) reportReaLineError(last->line, "class '%s' extends itself.", last->name);
                else reportReaLineError(last->line, "class '%s' extends itself, by way of '%s'.", last->name, up->name);
                pascal_semantic_error_count++;
                ok = false;
                last->parent = up = NULL;
            }
            if (up) count += up->ancestors + 1;
            for (up = first; up && up->ancestors == ANCESTORS_ON_WALK; up = up->parent) {
                up->ancestors = count--;
                if (up->ancestors == PSCAL_MAX_RECORD_EMBED_DEPTH + 1) {
                    reportReaLineError(up->line, "class '%s' has more than %d classes above it.", up->name,
                                       PSCAL_MAX_RECORD_EMBED_DEPTH);
                    pascal_semantic_error_count++;
                    ok = false;
                }
            }
        }
    }
    return ok;
}

/* ------------------------------------------------------------------------- */
/*  Override checking                                                        */
/* ------------------------------------------------------------------------- */

static bool paramTypeEquals(AST *a, AST *b) {
    if (!a || !b) return a == b;
    if (a->var_type != b->var_type) return false;
    AST *at = a->right;  /* type node */
    AST *bt = b->right;
    if (at && bt && at->token && bt->token) {
        if (strcasecmp(at->token->value, bt->token->value) != 0) return false;
    }
    return true;
}

static bool signaturesMatch(AST *a, AST *b) {
    if (!a || !b) return a == b;
    if (a->var_type != b->var_type) return false;
    if (a->child_count != b->child_count) return false;
    for (int i = 0; i < a->child_count; i++) {
        if (!paramTypeEquals(a->children[i], b->children[i])) return false;
    }
    return true;
}

static void checkOverrides(void) {
    if (!class_table) return;
    for (int i = 0; i < HASHTABLE_SIZE; i++) {
        Symbol *s = class_table->buckets[i];
        while (s) {
            ClassInfo *ci = s->value ? PSCAL_VALUE_PTR(*s->value, ClassInfo) : NULL;
            if (ci && ci->parent && ci->path == gImportingModulePath) {
                HashTable *methods = ensureClassMethods(ci);
                if (!methods) {
                    s = s->next;
                    continue;
                }
                for (int j = 0; j < HASHTABLE_SIZE; j++) {
                    Symbol *m = methods->buckets[j];
                    while (m) {
                        ClassInfo *p = ci->parent;
                        Symbol *pm = NULL;
                        while (p && !pm) {
                            HashTable *parentMethods = ensureClassMethods(p);
                            pm = parentMethods ? hashTableLookup(parentMethods, m->name) : NULL;
                            if (!pm) p = p->parent;
                        }
                        if (pm) {
                            AST *childDecl = (AST *)m->type_def;
                            AST *parentDecl = (AST *)pm->type_def;
                            if (!signaturesMatch(childDecl, parentDecl)) {
                                reportReaLineError(declarationLine(childDecl),
                                                   "method '%s' of class '%s' must have the parameters and the result "
                                                   "that it has in class '%s', which '%s' extends.",
                                                   m->name, ci->name, p->name, ci->name);
                                pascal_semantic_error_count++;
                            }
                        }
                        m = m->next;
                    }
                }
            }
            s = s->next;
        }
    }
}

/* A class may declare a field of the class it extends once more, to let it begin with another value: the two are one
 * field, which the methods of both use. So it must have the same type, and a constant can't be one. */
static void checkFieldsDeclaredAgain(void) {
    for (int i = 0; class_table && i < HASHTABLE_SIZE; i++) {
        for (Symbol *s = class_table->buckets[i]; s; s = s->next) {
            ClassInfo *ci = s->value ? PSCAL_VALUE_PTR(*s->value, ClassInfo) : NULL;
            AST *record = ci && ci->parent && ci->path == gImportingModulePath ? lookupType(ci->name) : NULL;
            for (int j = 0; record && record->type == AST_RECORD_TYPE && j < record->child_count; j++) {
                AST *member = record->children[j];
                bool constant = member && member->type == AST_CONST_DECL;
                if (!member || (!constant && member->type != AST_VAR_DECL)) continue;
                const Token *token = constant ? member->token : member->child_count > 0 ? member->children[0]->token : NULL;
                if (!token || !token->value) continue;
                const AST *field = classMember(ci->parent->name, token->value, false);
                const AST *other = classMember(ci->parent->name, token->value, true);
                if (constant ? field != NULL : other != NULL) {
                    reportReaLineError(token->line, "'%s' is a %s of class '%s', which '%s' extends, and cannot be a %s here.",
                                       token->value, constant ? "field" : "constant", ci->parent->name, ci->name,
                                       constant ? "constant" : "field");
                    pascal_semantic_error_count++;
                } else if (!constant && field && !sameType(member->right, field->right)) {
                    reportReaLineError(token->line, "the field '%s' has another type in class '%s', which '%s' extends: "
                                                    "the two are one field.",
                                       token->value, ci->parent->name, ci->name);
                    pascal_semantic_error_count++;
                }
            }
        }
    }
}

/* ------------------------------------------------------------------------- */
/*  Inherited method alias insertion                                        */
/* ------------------------------------------------------------------------- */

static void addInheritedMethodAliases(void) {
    if (!class_table || !procedure_table) return;

    for (int i = 0; i < HASHTABLE_SIZE; i++) {
        Symbol *s = class_table->buckets[i];
        while (s) {
            ClassInfo *ci = s->value ? PSCAL_VALUE_PTR(*s->value, ClassInfo) : NULL;
            if (ci && ci->parent) {
                HashTable *childMethods = ensureClassMethods(ci);
                if (!childMethods) {
                    s = s->next;
                    continue;
                }
                ClassInfo *p = ci->parent;
                while (p) {
                    for (int j = 0; j < HASHTABLE_SIZE; j++) {
                        Symbol *m = p->methods ? p->methods->buckets[j] : NULL;
                        while (m) {
                            /* Skip if subclass defines/overrides this method */
                            if (!hashTableLookup(childMethods, m->name)) {
                                char classLower[MAX_SYMBOL_LENGTH];
                                lowerCopy(ci->name, classLower);
                                char aliasName[MAX_SYMBOL_LENGTH * 2];
                                snprintf(aliasName, sizeof(aliasName), "%s.%s", classLower, m->name);
                                if (!hashTableLookup(procedure_table, aliasName)) {
                                    /* Find parent's fully qualified symbol */
                                    char parentLower[MAX_SYMBOL_LENGTH];
                                    lowerCopy(p->name, parentLower);
                                    char targetName[MAX_SYMBOL_LENGTH * 2];
                                    snprintf(targetName, sizeof(targetName), "%s.%s", parentLower, m->name);
                                    Symbol *target = hashTableLookup(procedure_table, targetName);
                                    target = resolveSymbolAlias(target);
                                    if (target) {
                                        Symbol *alias = (Symbol *)calloc(1, sizeof(Symbol));
                                        if (alias) {
                                            alias->name = strdup(aliasName);
                                            alias->is_alias = true;
                                            alias->real_symbol = target;
                                            alias->type = target->type;
                                            alias->type_def = target->type_def ? copyAST(target->type_def) : NULL;
                                            if (alias->type_def && alias->type_def->token) {
                                                size_t ln = strlen(ci->name) + 1 + strlen(m->name) + 1;
                                                char *full = (char *)malloc(ln);
                                                if (full) {
                                                    snprintf(full, ln, "%s.%s", ci->name, m->name);
                                                    free(alias->type_def->token->value);
                                                    alias->type_def->token->value = full;
                                                    alias->type_def->token->length = (int)strlen(full);
                                                }
                                            }
                                            hashTableInsert(procedure_table, alias);
                                        }
                                    }
                                }
                            }
                            m = m->next;
                        }
                    }
                    p = p->parent;
                }
            }
            s = s->next;
        }
    }
}

/* ------------------------------------------------------------------------- */
/*  Field/method usage checks                                                */
/* ------------------------------------------------------------------------- */

static Symbol *lookupField(ClassInfo *ci, const char *name) {
    if (!ci || !name) return NULL;
    char lower[MAX_SYMBOL_LENGTH];
    lowerCopy(name, lower);
    ClassInfo *curr = ci;
    while (curr) {
        Symbol *s = hashTableLookup(curr->fields, lower);
        if (s) return s;
        curr = curr->parent;
    }
    return NULL;
}

/* "Unknown field 'm' on class 'P'.", and for Aether, which has types and no
 * classes, the fields there are. */
static Symbol *lookupMethod(ClassInfo *ci, const char *name);
static PSCAL_THREAD_LOCAL int gLastUnknownFieldLine = -1;
static PSCAL_THREAD_LOCAL char gLastUnknownField[16][160];
static PSCAL_THREAD_LOCAL int gLastUnknownFieldCount = 0;
static PSCAL_THREAD_LOCAL const char *gLastUnknownFieldModule = NULL;
/* Whether `cls` extends a type that an error is reported about: then nobody knows what it has. */
static bool hasWrongAncestor(const char *cls) {
    for (ClassInfo *ci = lookupClass(cls); ci && ci->parent_name; ci = ci->parent) {
        if (isWrongType(ci->parent_name)) return true;
    }
    return false;
}

/* The class at `cls` or above it that has the static member `name`, or NULL. */
static const char *ownerOfStatic(const char *cls, const char *name) {
    const ClassInfo *ci = lookupClass(cls);
    for (int up = 0; ci && up <= PSCAL_MAX_RECORD_EMBED_DEPTH; up++, ci = ci->parent) {
        char full[MAX_SYMBOL_LENGTH * 3 + 2];
        snprintf(full, sizeof(full), "%s$%s", ci->name, name);
        if (findStaticDeclarationInAST(full, NULL, gProgramRoot) || findGlobalFunctionDecl(full)) return ci->name;
        for (int i = 0; i < gLoadedModuleCount; i++) {
            if (gLoadedModules[i] && findModuleExport(gLoadedModules[i], full)) return ci->name;
        }
    }
    return NULL;
}

static void reportNoField(int line, const char *field, const char *cls) {
    const char *owner = ownerOfStatic(cls, field);
    if (owner) {
        reportReaLineError(line, "'%s' is static and belongs to no object: write '%s.%s'.", field, owner, field);
    } else {
        reportReaLineError(line, "Unknown field '%s' on class '%s'.", field, cls);
    }
}

static void reportUnknownField(int line, const char *field, const char *cls) {
    if (hasWrongAncestor(cls)) return;
    /* `e.first.c_str()` on a record without `first` visits the access three
     * times (the call's receiver, its type, the argument), so the same
     * FIELD-002 and hint were printed three times for one line (a C++ walk,
     * 2026-12-06). For Aether, once per type, field and line; the caller still
     * counts each. */
    if (frontendIsAether()) {
        char key[160];
        snprintf(key, sizeof(key), "%s.%s", cls ? cls : "", field ? field : "");
        if (line != gLastUnknownFieldLine || gImportingModulePath != gLastUnknownFieldModule) {
            gLastUnknownFieldLine = line;
            gLastUnknownFieldModule = gImportingModulePath;
            gLastUnknownFieldCount = 0;
        }
        for (int i = 0; i < gLastUnknownFieldCount; i++) {
            if (strcmp(gLastUnknownField[i], key) == 0) return;
        }
        if (gLastUnknownFieldCount < 16) {
            snprintf(gLastUnknownField[gLastUnknownFieldCount], sizeof(gLastUnknownField[0]), "%s", key);
            gLastUnknownFieldCount++;
        }
    }
    char names[256];
    size_t used = 0;
    names[0] = '\0';
    AST *type = frontendIsAether() && cls ? lookupType(cls) : NULL;
    AST *rec = type;
    while (rec && rec->type != AST_RECORD_TYPE && rec->right && rec->right != rec) rec = rec->right;
    if (rec && rec->type == AST_RECORD_TYPE) {
        for (int i = 0; i < rec->child_count && used < sizeof(names) - 1; i++) {
            AST *f = rec->children[i];
            if (!f || f->type != AST_VAR_DECL) continue;
            for (int j = 0; j < f->child_count && used < sizeof(names) - 1; j++) {
                AST *v = f->children[j];
                const char *n = v && v->token ? v->token->value : NULL;
                if (!n || strncmp(n, "__", 2) == 0) continue;
                int w = snprintf(names + used, sizeof(names) - used, "%s%s", used ? ", " : "", n);
                if (w > 0) used += (size_t)w;
            }
        }
    }
    if (!frontendIsAether())
        reportNoField(line, field ? field : "(null)", cls);
    else if (cls && strncmp(cls, "__AetherTuple", 13) == 0) {
        reportReaLineError(line, "Unknown field '%s' on a tuple.", field ? field : "(null)");
        fprintf(stderr, "hint: a tuple's parts are `t.0` and `t.1`, or take them apart with `let (a, b) = f();`.\n");
    } else if (names[0]) {
        reportReaLineError(line, "Unknown field '%s' on type '%s'. Its fields are: %s.",
                           field ? field : "(null)", cls, names);
        /* `type Player { string: name; int: score }`: "Its fields are: string,
         * int." sent a model's reads to `best.int` before the declaration's own
         * messages were read (a model tester's round 481). */
        const char *fieldHint = reaFrontendUnknownFieldHint(cls, field);
        if (fieldHint) fprintf(stderr, "hint: %s\n", fieldHint);
    } else
        reportReaLineError(line, "Unknown field '%s' on type '%s'.", field ? field : "(null)", cls);
    if (frontendIsAether() && field && cls && lookupMethod(lookupClass(cls), field))
        fprintf(stderr, "hint: '%s' is a method: call it, `x.%s(...)`.\n", field, field);
}

/* `access` names a field its receiver does not have. It is met again on the way to every field read
 * from it (`p.nope.a.b`), so it is marked, and only the first time counts. */
static void noteUnknownField(AST *access, const char *field, const char *cls) {
    if (access->unknown_field) return;
    access->unknown_field = true;
    reportUnknownField(access->token ? access->token->line : 0, field, cls);
    pascal_semantic_error_count++;
}

static Symbol *lookupConstMember(ClassInfo *ci, const char *name) {
    Symbol *sym = lookupField(ci, name);
    if (sym && sym->is_const) {
        return sym;
    }
    return NULL;
}

static Symbol *lookupMethod(ClassInfo *ci, const char *name) {
    if (!ci || !name) return NULL;
    char lower[MAX_SYMBOL_LENGTH];
    lowerCopy(name, lower);
    ClassInfo *curr = ci;
    while (curr) {
        HashTable *methods = ensureClassMethods(curr);
        Symbol *s = methods ? hashTableLookup(methods, lower) : NULL;
        if (s) return s;
        curr = curr->parent;
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/*  Virtual method slot assignment                                           */
/* ------------------------------------------------------------------------- */

/*
 * Each class used to number its own methods from zero -- parser.c resets
 * `p->currentMethodIndex = 0` at every class body -- but a subclass's vtable is
 * built by filling the slots it does not define itself from its parent's table
 * (mergeParentTable(), pscal-core compiler.c). Those two rules only agree if a
 * subclass's own methods start *after* the slots its ancestors already occupy.
 * Per-class numbering collides instead: for `Cube extends Square extends Shape`,
 * `Cube.volume` and `Square.area` both claimed slot 1, so `myself.area()` inside
 * volume() dispatched through cube_vtable[1] back into volume() itself -- "VM
 * Error: Call stack overflow". The two-level shape was wrong in the same way but
 * silently: a call to an inherited method simply ran whichever method the
 * subclass had given that index.
 *
 * The layout below is the usual single-inheritance one: a class's own methods
 * start at its parent's total, an override reuses the ancestor slot it overrides,
 * and everything else takes the next free slot.
 *
 * This belongs here rather than in the parser because only now -- after
 * linkParents() -- is the whole hierarchy known, so a parent declared after its
 * child, or imported from another module, gets the same layout as a textually
 * ordered one. Slots are stamped on the live declaration nodes; the
 * procedure_table snapshots (and, via real_symbol, the inherited-method aliases
 * addInheritedMethodAliases() publishes) pick them up from there when
 * refreshProcedureMethodCopies() re-copies at the end of the analysis pass.
 */
static int assignClassVTableSlots(ClassInfo *ci) {
    if (!ci) return 0;
    if (ci->vtable_slots_assigned) return ci->vtable_slot_count;
    if (ci->parent_name && !ci->parent) {
        /* Parent unresolved: either linkParents() already reported it unknown, or
         * it lives in a unit not loaded yet. Either way we cannot know where this
         * class's slots start, so leave it unassigned and let a later analysis
         * pass -- this runs once per module plus once for the main program -- lay
         * it out against a linked parent. */
        return 0;
    }
    ci->vtable_slots_assigned = true;

    int next = ci->parent ? assignClassVTableSlots(ci->parent) : 0;

    HashTable *methods = ensureClassMethods(ci);
    int count = 0;
    if (methods) {
        for (int i = 0; i < HASHTABLE_SIZE; i++) {
            for (Symbol *m = methods->buckets[i]; m; m = m->next) {
                if (m->type_def && m->type_def->is_virtual) count++;
            }
        }
    }

    if (count > 0) {
        Symbol **ordered = (Symbol **)malloc(sizeof(Symbol *) * (size_t)count);
        if (!ordered) {
            ci->vtable_slot_count = next;
            return next;
        }
        /* Hash order is arbitrary, so recover declaration order from the indices
         * we are about to overwrite: the parser numbered a class's own methods
         * 0..n-1 as it read them. */
        int n = 0;
        for (int i = 0; i < HASHTABLE_SIZE; i++) {
            for (Symbol *m = methods->buckets[i]; m; m = m->next) {
                if (!m->type_def || !m->type_def->is_virtual) continue;
                int j = n++;
                while (j > 0 && ordered[j - 1]->type_def->i_val > m->type_def->i_val) {
                    ordered[j] = ordered[j - 1];
                    j--;
                }
                ordered[j] = m;
            }
        }
        for (int i = 0; i < n; i++) {
            Symbol *inherited = ci->parent ? lookupMethod(ci->parent, ordered[i]->name) : NULL;
            if (inherited && inherited->type_def && inherited->type_def->is_virtual) {
                ordered[i]->type_def->i_val = inherited->type_def->i_val;
            } else {
                ordered[i]->type_def->i_val = next++;
            }
        }
        free(ordered);
    }

    ci->vtable_slot_count = next;
    return next;
}

static void assignVTableSlots(void) {
    if (!class_table) return;
    for (int i = 0; i < HASHTABLE_SIZE; i++) {
        for (Symbol *s = class_table->buckets[i]; s; s = s->next) {
            ClassInfo *ci = s->value ? PSCAL_VALUE_PTR(*s->value, ClassInfo) : NULL;
            if (ci) assignClassVTableSlots(ci);
        }
    }
}

static void refreshProcedureMethodCopies(void) {
    if (!procedure_table) return;
    for (int i = 0; i < HASHTABLE_SIZE; i++) {
        Symbol *sym = procedure_table->buckets[i];
        while (sym) {
            AST *source = NULL;
            if (sym->value && AS_POINTER(*sym->value)) {
                source = (AST*)AS_POINTER(*sym->value);
            } else if (sym->real_symbol && sym->real_symbol->value &&
                       AS_POINTER(*sym->real_symbol->value)) {
                source = (AST*)AS_POINTER(*sym->real_symbol->value);
            }
            if (source) {
                AST *updated = copyAST(source);
                if (updated) {
                    if (sym->value && sym->type_def && sym->type_def != source) {
                        freeAST(sym->type_def);
                    }
                    sym->type_def = updated;
                }
            }
            sym = sym->next;
        }
    }
}

/* Procedure/function symbols are registered into procedure_table as a
 * standalone copyAST() snapshot at parse time (rea's parseFunctionDecl tail
 * and aether's registerFunctionSymbol both do this; see ast_parser.c's
 * registerFunctionSymbol comment "mirrors rea parseFunctionDecl tail"). A
 * parameter typed with a class exported from a `use`/`#import`ed module is
 * still a bare AST_TYPE_REFERENCE/TYPE_UNKNOWN at that point -- the module
 * hasn't been loaded yet -- so the snapshot bakes in the unresolved shape.
 * reaResolveForwardClassRefs(root) above heals the *live* program tree once
 * imports are loaded, but a procedure_table entry's type_def is a disconnected
 * copy: healing the live tree never reaches it. Unlike refreshProcedureMethodCopies,
 * this doesn't need sym->value to point back at a live node (aether's
 * registerFunctionSymbol never sets it) -- reaResolveForwardClassRefs can heal
 * the snapshot in place by re-resolving each unresolved reference against the
 * now-fully-populated type table.
 *
 * Left unfixed, pscal-core's compileStatement() reads a callee's parameter
 * type straight from this stale snapshot: resolveTypeAlias() descends into
 * the still-bare AST_TYPE_REFERENCE, looks the class up successfully (it's
 * loaded by compile time) and returns its AST_RECORD_TYPE node directly
 * instead of a POINTER wrapper -- and that node's own var_type was never
 * stamped away from newASTNode's TYPE_VOID default, so the diagnostic reports
 * "expects type VOID" for what is actually a record-typed parameter. */
static void resolveForwardClassRefsInProcedureTable(void) {
    if (!procedure_table) return;
    for (int i = 0; i < HASHTABLE_SIZE; i++) {
        Symbol *sym = procedure_table->buckets[i];
        while (sym) {
            if (sym->type_def) {
                reaResolveForwardClassRefs(sym->type_def);
            }
            sym = sym->next;
        }
    }
}

/* The type that the function of `call` returns; NULL when it returns nothing or is not known. */
static AST *resultTypeOfCall(const AST *call) {
    if (!call->token || !call->token->value) return NULL;
    char name[MAX_SYMBOL_LENGTH];
    lowerCopy(call->token->value, name);
    const Symbol *sym = resolveSymbolAlias(lookupProcedure(name));
    const AST *routine = sym ? sym->type_def : NULL;
    return routine && routine->type == AST_FUNCTION_DECL ? routine->right : NULL;
}

static const char *resolveExprClass(AST *expr, ClassInfo *currentClass) {
    if (!expr || astNoRoomFor(expr)) return NULL;
    switch (expr->type) {
    case AST_VARIABLE: {
        if (!expr->token || !expr->token->value) return NULL;
        /*
         * The current object reference can appear as the implicit
         * parameter "myself".  If semantic lookup fails, fall back to
         * the class currently being validated so that expressions like
         * `my.field` or `my.method()` resolve correctly.
         */
        if (currentClass && expr->token && expr->token->value &&
            (strcasecmp(expr->token->value, "myself") == 0 ||
             strcasecmp(expr->token->value, "my") == 0)) {
            return currentClass->name;
        }
        AST *decl = findStaticDeclarationInAST(expr->token->value, expr, gProgramRoot);
        if (decl && isSelfInitializingDeclarationUse(decl, expr)) {
            decl = NULL;
        }
        if (!decl && currentClass) {
            Symbol *fs = lookupField(currentClass, expr->token->value);
            if (fs && fs->type_def) decl = fs->type_def;
        }
        if (decl && decl->right) {
            AST *type = decl->right;
            /* Drill through array and pointer wrappers */
            while (type && (type->type == AST_ARRAY_TYPE || type->type == AST_POINTER_TYPE)) {
                type = type->right;
            }
            if (type && type->type == AST_TYPE_REFERENCE && type->token) {
                return type->token->value;
            }
            if (type && type->token) {
                return type->token->value;
            }
        } else if (decl && decl->type == AST_CONST_DECL && decl->left) {
            AST *type = decl->left;

            while (type && (type->type == AST_ARRAY_TYPE || type->type == AST_POINTER_TYPE)) {
                type = type->right;
            }
            if (type && type->type == AST_TYPE_REFERENCE && type->token) {
                return type->token->value;
            }
            if (type && type->token) {
                return type->token->value;
            }
        }
        return NULL;
    }
    case AST_ARRAY_ACCESS:
    case AST_FIELD_ACCESS: {
        if (expr->unknown_field) return NULL;
        const char *base = resolveExprClass(expr->left, currentClass);
        if (!base) {
            expr->unknown_field = expr->left && expr->left->unknown_field;
            return NULL;
        }
        if (expr->type == AST_ARRAY_ACCESS) return base;
        ClassInfo *ci = lookupClass(base);
        if (!ci) return NULL;
        const char *fname = expr->right && expr->right->token ? expr->right->token->value : NULL;
        Symbol *fs = lookupField(ci, fname);
        if (!fs) {
            noteUnknownField(expr, fname, base);
            return NULL;
        }
        if (fs->type_def) {
            AST *type = fs->type_def;
            while (type && (type->type == AST_ARRAY_TYPE || type->type == AST_POINTER_TYPE)) {
                type = type->right;
            }
            if (type && type->token) {
                return type->token->value;
            }
        }
        return NULL;
    }
    case AST_NEW:
        return expr->token ? expr->token->value : NULL;
    case AST_PROCEDURE_CALL: {
        const AST *type = frontendIsAether() ? NULL : resultTypeOfCall(expr);
        while (type && (type->type == AST_POINTER_TYPE || type->type == AST_ARRAY_TYPE)) type = type->right;
        return type && (type->type == AST_TYPE_REFERENCE || type->type == AST_TYPE_IDENTIFIER) && type->token
                   ? type->token->value : NULL;
    }
    default:
        return NULL;
    }
}

static void validateNodeInternal(AST *node, ClassInfo *currentClass);

/* The type of a value that has been looked at, as a declaration would name it; NULL when nothing says. */
static AST *typeOfValue(AST *value, ClassInfo *cls, int line) {
    AST *type = value->type == AST_PROCEDURE_CALL ? resultTypeOfCall(value) : NULL;
    if (!type) type = value->type_def;
    if (type && type->type == AST_POINTER_TYPE && type->right && type->right->type == AST_TYPE_REFERENCE &&
        type->right->token && !lookupClass(type->right->token->value)) return NULL; // a character of a string
    switch (type ? type->type : AST_NOOP) {
        case AST_TYPE_IDENTIFIER:
        case AST_TYPE_REFERENCE:
        case AST_POINTER_TYPE:
        case AST_PROC_PTR_TYPE:
        case AST_ARRAY_TYPE:
            return copyAST(type);
        default:
            break;
    }
    const char *name = resolveExprClass(value, cls);
    if (name && lookupClass(name)) {
        AST *ref = newASTNode(AST_TYPE_REFERENCE, newToken(TOKEN_IDENTIFIER, name, line, 0));
        setTypeAST(ref, TYPE_RECORD);
        AST *pointer = newASTNode(AST_POINTER_TYPE, NULL);
        setTypeAST(pointer, TYPE_POINTER);
        setRight(pointer, ref);
        return pointer;
    }
    return value->var_type == TYPE_POINTER ? NULL : cloneTypeForVar(value->var_type, NULL, line);
}

/* The type of the elements that `for (str s : split(...))` wants, where nothing says what the list holds. */
static AST *typeOfRounds(const AST *decl) {
    const AST *block = decl->parent;
    const AST *loop = block && block->type == AST_COMPOUND && block->child_count == 4 ? block->children[3] : NULL;
    const AST *round = loop && loop->type == AST_WHILE && loop->right && loop->right->child_count > 0 ? loop->right->children[0] : NULL;
    const AST *take = round && round->child_count > 0 ? round->children[0] : NULL;
    if (!take || take->type != AST_VAR_DECL || !take->right) return NULL;
    AST *type = newASTNode(AST_ARRAY_TYPE, NULL);
    setTypeAST(type, TYPE_ARRAY);
    setRight(type, copyAST(take->right));
    return type;
}

/* A variable that expandMatch() or `for (x : list)` made takes the type of its value, which can be told by now. */
static void settleMatchVariable(AST *decl, ClassInfo *cls) {
    AST *value = decl->left, *var = decl->children[0];
    validateNodeInternal(value, cls);
    annotateTypes(value, findEnclosingFunction(decl), gProgramRoot);
    AST *type = typeOfValue(value, cls, var->token->line);
    if (strncmp(var->token->value, "__rea_list_", 11) == 0) {
        bool unknown = (!type || type->var_type == TYPE_UNKNOWN || type->var_type == TYPE_VOID) && decl->left->type != AST_NIL;
        if (unknown || (type && type->type != AST_ARRAY_TYPE && type->var_type == TYPE_ARRAY)) {
            AST *wanted = typeOfRounds(decl);
            if (wanted && type) freeAST(type);
            if (wanted) type = wanted;
        } else if (!type || (type->type != AST_ARRAY_TYPE && !isPascalStringType(type->var_type))) {
            reportReaLineError(var->token->line, "'for' goes through an array or a string, and this is %s.",
                               type && type->var_type != TYPE_VOID ? typeName(type) : "nil");
            pascal_semantic_error_count++;
        }
    } else if (type && type->type == AST_ARRAY_TYPE) {
        reportReaLineError(var->token->line, "'match' cannot compare a whole array.");
        pascal_semantic_error_count++;
    }
    if (!type) {
        type = newASTNode(AST_TYPE_REFERENCE, newToken(TOKEN_IDENTIFIER, "?", var->token->line, 0));
        setTypeAST(type, TYPE_UNKNOWN);
    }
    setRight(decl, type);
    setTypeAST(decl, type->var_type);
    setTypeAST(var, type->var_type);
    validateNodeInternal(var, cls);
}

/* A default value is worked out where the call is. When a name in it means a local variable there, another one than at
 * `declared`, the function, that function would get the wrong value. */
static const char *nameTakenByLocal(AST *value, AST *call, AST *declared) {
    if (!value || astNoRoomFor(value)) return NULL;
    if (value->type == AST_VARIABLE && value->token && value->token->value) {
        AST *decl = findStaticDeclarationInAST(value->token->value, call, gProgramRoot);
        if (!decl || !findEnclosingFunction(decl)) return NULL;
        return declared && findStaticDeclarationInAST(value->token->value, declared, gProgramRoot) == decl
                   ? NULL : value->token->value;
    }
    const char *name = nameTakenByLocal(astOwnLeft(value), call, declared);
    if (!name && value->type != AST_FIELD_ACCESS) name = nameTakenByLocal(value->right, call, declared);
    for (int i = 0; !name && i < value->child_count; i++) name = nameTakenByLocal(value->children[i], call, declared);
    return name;
}

/* Nothing can hold a function: what named one without calling it stopped the program at run time. */
static void reportFunctionAsValue(const AST *name) {
    const char *function = name->token->value, *dot = strrchr(function, '.');
    if (dot) function = dot + 1;
    reportReaLineError(name->token->line, "'%s' is a function: call it, '%s(...)'.", function, function);
    pascal_semantic_error_count++;
}

/* `n.x` and `n.f()` where `n` is a number, a string and so on. */
static void reportNoMember(int line, const char *kind, const char *member) {
    if (*kind == 'f' && isBuiltin(member)) {
        reportReaLineError(line, "'%s' is a function: call it, '.%s()'.", member, member);
    } else {
        reportReaLineError(line, "Unknown %s '%s': what stands before the '.' is no object.", kind, member);
    }
    pascal_semantic_error_count++;
}

/* What the program calls the function of `call`: the validation has put the class or the module in front. */
static void nameOfCall(const AST *call, char *name, size_t size) {
    const char *full = call->token->value, *dot = strrchr(full, '.');
    if (call->type != AST_PROCEDURE_CALL || !dot) {
        snprintf(name, size, "%s", full);
    } else if (call->i_val == 1) {
        size_t cls = (size_t)(dot - full);
        bool constructor = strlen(dot + 1) == cls && strncasecmp(full, dot + 1, cls) == 0;
        snprintf(name, size, "super%s", constructor ? "" : dot);
    } else {
        char prefix[MAX_SYMBOL_LENGTH];
        snprintf(prefix, sizeof(prefix), "%.*s", (int)(dot - full), full);
        const ReaModuleBinding *binding = call->left ? NULL : findActiveBinding(prefix);
        const ReaModuleInfo *module = binding ? binding->module : NULL;
        bool own = module && (module->in_progress || standsIn(call, module->module_node));
        snprintf(name, size, "%s", call->left || own ? dot + (dot[1] == '@' ? 2 : 1) : full);
    }
}

/* The entry of a function in the tables of the functions around `node`, or else in the program's. */
static Symbol *lookupRoutineFrom(AST *node, const char *name) {
    for (AST *outer = findEnclosingFunction(node); outer && !frontendIsAether(); outer = findEnclosingFunction(outer)) {
        Symbol *sym = outer->symbol_table ? hashTableLookup((HashTable *)outer->symbol_table, name) : NULL;
        if (sym) return sym;
    }
    return lookupProcedure(name);
}

/* Whether a call gives a function as many values as it takes. For those left out at the end the
 * function's own are put in. `receiver` is 1 when the first value of the call is the object it is for, and `declared`
 * the function in this file, if it is there. */
static void checkArguments(AST *call, AST *routine, int receiver, AST *declared) {
    char name[MAX_SYMBOL_LENGTH];
    nameOfCall(call, name, sizeof(name));
    int hidden = paramIsImplicitSelf(getFunctionParam(routine, 0)) ? 1 : 0;
    int takes = countFunctionParams(routine) - hidden, gives = call->child_count - receiver;
    if (gives > takes) {
        reportReaLineError(call->token->line, "Too many arguments for '%s'.", name);
        pascal_semantic_error_count++;
        return;
    }
    for (int i = gives; i < takes; i++) {
        AST *param = getFunctionParam(routine, i + hidden);
        if (!param || !param->left) {
            reportReaLineError(call->token->line, "Not enough arguments for '%s'.", name);
            pascal_semantic_error_count++;
            return;
        }
        const char *taken = nameTakenByLocal(param->left, call, declared);
        if (taken) {
            reportReaLineError(call->token->line, "'%s' has a default value that reads '%s', which is a local "
                               "variable here: give the value.", name, taken);
            pascal_semantic_error_count++;
            return;
        }
        addChild(call, copyAST(param->left));
    }
    const AST *params = routine->left, *types = call->type == AST_PROCEDURE_CALL ? call->extra : NULL;
    int typeParams = params && params->type == AST_COMPOUND ? params->child_count : 0;
    if (types && types->type == AST_COMPOUND && types->child_count > 0 && types->child_count != typeParams) {
        if (typeParams > 0) {
            reportReaLineError(call->token->line, "'%s' has %d type parameter%s, not %d.", name, typeParams,
                               typeParams == 1 ? "" : "s", types->child_count);
        } else {
            reportReaLineError(call->token->line, "'%s' has no type parameters.", name);
        }
        pascal_semantic_error_count++;
    }
}

/* `new C(...)` runs the constructor of C itself; that of a class above it is for `super(...)`. */
static void checkConstruction(AST *node) {
    ClassInfo *ci = node->token && node->token->value ? lookupClass(node->token->value) : NULL;
    char name[MAX_SYMBOL_LENGTH];
    if (!ci || !ci->methods) return;
    lowerCopy(ci->name, name);
    Symbol *own = hashTableLookup(ci->methods, name);
    if (own && own->type_def) {
        checkArguments(node, own->type_def, 0, NULL);
    } else if (node->child_count > 0) {
        reportReaLineError(node->token->line, "class '%s' has no constructor of its own, so 'new' takes no arguments "
                           "for it.", ci->name);
        pascal_semantic_error_count++;
    }
}

/* Refuses to change a constant. `target` is what an assignment, or a routine such as inc(), writes to. */
static void checkNotConstant(AST *target, ClassInfo *clsContext) {
    while (target && target->type == AST_ARRAY_ACCESS && !frontendIsAether()) target = target->left;
    if (!target) return;
    if (target->type == AST_VARIABLE && target->token && target->token->value) {
        if (!frontendIsAether()) return; // settleName() has seen it
        const char *name = target->token->value;
        AST *decl = findStaticDeclarationInAST(name, target, gProgramRoot);
        if (decl && decl->type == AST_CONST_DECL) reportConstWrite(target->token->line, name, NULL);
    } else if (!frontendIsAether() && target->type == AST_FIELD_ACCESS && target->right && target->right->token) {
        ClassInfo *ci = lookupClass(resolveExprClass(target->left, clsContext));
        if (ci && lookupConstMember(ci, target->right->token->value)) {
            reportConstWrite(target->right->token->line, target->right->token->value, NULL);
        }
    }
}

static AST *stringNode(const char *text, int line) {
    AST *node = newASTNode(AST_STRING, newToken(TOKEN_STRING_CONST, text, line, 0));
    setTypeAST(node, TYPE_STRING);
    node->i_val = (int)strlen(text);
    return node;
}

/* The class `cls` and those above it, ";Late;Problem;". */
static AST *classesNode(const char *cls, int line) {
    char text[2048];
    size_t used = (size_t)snprintf(text, sizeof(text), ";%s;", cls);
    ClassInfo *ci = lookupClass(cls);
    for (ci = ci ? ci->parent : NULL; ci && used < sizeof(text); ci = ci->parent) {
        used += (size_t)snprintf(text + used, sizeof(text) - used, "%s;", ci->name);
    }
    return stringNode(text, line);
}

static bool validatesItself(AST *node, ClassInfo *cls) {
    const char *name = node->token ? node->token->value : NULL;
    if (!name || node->left) return false;
    if (strncmp(name, "__pas_try_", 10) == 0 || strcmp(name, "__rea_rethrow") == 0 || strcmp(name, "__rea_thrown") == 0) return true;
    int line = node->token->line;
    if (strcmp(name, "__rea_throw") == 0 && node->child_count == 1) {
        AST *value = node->children[0];
        validateNodeInternal(value, cls);
        annotateTypes(value, findEnclosingFunction(node), gProgramRoot);
        AST *type = typeOfValue(value, cls, line);
        const char *of = resolveExprClass(value, cls);
        const char *why = NULL;
        if (value->type == AST_NIL) why = "'nil'";
        else if (type && type->type == AST_ARRAY_TYPE) why = "an array";
        else if (type && (type->var_type == TYPE_FILE || type->var_type == TYPE_MEMORYSTREAM)) why = "a file or a memory stream";
        if (why) {
            reportReaLineError(line, "%s cannot be thrown: throw a number, a string or an object.", why);
            pascal_semantic_error_count++;
        }
        bool object = of && lookupClass(of) && type && type->var_type == TYPE_POINTER;
        addChild(node, object ? classesNode(of, line) : stringNode("", line));
        if (type) freeAST(type);
        return true;
    }
    if (strcmp(name, "__rea_caught") == 0 && node->child_count == 0) {
        const AST *handler = node->parent ? node->parent->right : NULL;
        const AST *decl = handler && handler->child_count > 0 ? handler->children[0] : NULL;
        const AST *type = decl ? decl->right : NULL;
        const char *of = type && type->type == AST_POINTER_TYPE && type->right && type->right->token ? type->right->token->value : NULL;
        const char *kind = NULL;
        char cls_text[MAX_SYMBOL_LENGTH + 2];
        VarType is = type ? type->var_type : TYPE_UNKNOWN;
        if (of && lookupClass(of)) {
            snprintf(cls_text, sizeof(cls_text), ";%s;", of);
            kind = cls_text;
        } else if (is == TYPE_BOOLEAN) kind = "bool";
        else if (isPascalCharType(is)) kind = "char";
        else if (isPascalStringType(is)) kind = "str";
        else if (isRealType(is)) kind = "real";
        else if (isIntlikeType(is)) kind = "int";
        else if ((!of || !isWrongType(of)) && !(type && type->type == AST_TYPE_REFERENCE && pascal_semantic_error_count > 0)) {
            reportReaLineError(line, "'catch' takes a number, a string, a character, a bool or an object of a class.");
            pascal_semantic_error_count++;
        }
        addChild(node, stringNode(kind ? kind : "", line));
        return true;
    }
    return strcmp(name, "__rea_throw") == 0 || strcmp(name, "__rea_caught") == 0;
}

static void validateNodeInternal(AST *node, ClassInfo *currentClass) {
    if (!node || astNoRoomFor(node)) return;
    if (node->type == AST_PROCEDURE_CALL && !frontendIsAether() && validatesItself(node, currentClass)) return;
    if (node->type == AST_VAR_DECL && !node->right && node->left && !frontendIsAether()) {
        settleMatchVariable(node, currentClass);
        return;
    }

    ClassInfo *clsContext = currentClass;
    const AST *seen = NULL; // the object of a field or a method, which was looked at first
    bool pushedGenericFrame = false;
    if (node->type == AST_FUNCTION_DECL || node->type == AST_PROCEDURE_DECL) {
        AST *generics = node->left;
        if (generics && generics->type == AST_COMPOUND) {
            pushGenericFrame();
            pushedGenericFrame = true;
            for (int i = 0; i < generics->child_count; i++) {
                AST *param = generics->children[i];
                if (param && param->token && param->token->value) {
                    addGenericTypeName(param->token->value);
                }
            }
        }
    } else if (node->type == AST_TYPE_DECL) {
        AST *generics = node->extra;
        if (generics && generics->type == AST_COMPOUND) {
            pushGenericFrame();
            pushedGenericFrame = true;
            for (int i = 0; i < generics->child_count; i++) {
                AST *param = generics->children[i];
                if (param && param->token && param->token->value) {
                    addGenericTypeName(param->token->value);
                }
            }
        }
    }
    if (node->type == AST_FUNCTION_DECL || node->type == AST_PROCEDURE_DECL) {
        const char *fullname = node->token ? node->token->value : NULL;
        const char *us = fullname ? strchr(fullname, '.') : NULL;
        if (us) {
            size_t len = (size_t)(us - fullname);
            char buf[MAX_SYMBOL_LENGTH];
            if (len >= sizeof(buf)) len = sizeof(buf) - 1;
            memcpy(buf, fullname, len);
            buf[len] = '\0';
            clsContext = lookupClass(buf);
        } else if (frontendIsAether() || !findEnclosingFunction(node)) {
            clsContext = NULL;
        }
    }

    if (node->type == AST_ASSIGN) checkNotConstant(node->left, clsContext);
    for (int i = 0; node->type == AST_PROCEDURE_CALL && i < node->child_count; i++) {
        if (callChangesArgument(node, i)) checkNotConstant(node->children[i], clsContext);
    }

    if (node->type == AST_VARIABLE && node->token && node->token->value) {
        if (node->parent && node->parent->type == AST_VAR_DECL) {
            AST *declParent = node->parent;
            AST *recordScope = declParent->parent;
            while (recordScope && recordScope->type == AST_COMPOUND) {
                recordScope = recordScope->parent;
            }
            if (recordScope && recordScope->type == AST_RECORD_TYPE) {
                if (declParent->right) {
                    node->type_def = declParent->right;
                    node->var_type = declParent->right->var_type;
                } else {
                    node->var_type = declParent->var_type;
                }
                if (pushedGenericFrame) popGenericFrame();
                return;
            }
        }
        /* This block resolves `node`'s type as *the field being accessed* in a
         * `recv.field` expression -- only valid when `node` is the FIELD_ACCESS's
         * `right` child (the field-name reference). `setLeft`/`setRight` both
         * stamp `child->parent = fieldAccess`, so a bare `node->parent->type ==
         * AST_FIELD_ACCESS` check (without the `node == fieldAccess->right`
         * guard below) also matches the `left` child -- the receiver expression.
         * Without the guard, a receiver whose own identifier happens to collide
         * with one of its type's field names (e.g. `let found: T = ...;
         * found.found` where T has a `found` field) gets its type wrongly
         * overwritten with that field's type instead of its own declared type,
         * corrupting the receiver and producing a spurious "Unknown field"
         * error downstream in the compiler's field-offset resolution. */
        if (node->parent && node->parent->type == AST_FIELD_ACCESS &&
            node == node->parent->right) {
            AST *fieldAccess = node->parent;
            const char *clsName = resolveExprClass(fieldAccess->left, clsContext);
            if (clsName) {
                ClassInfo *ci = lookupClass(clsName);
                if (ci) {
                    Symbol *fs = lookupField(ci, node->token->value);
                    if (fs && fs->type_def) {
                        node->type_def = copyAST(fs->type_def);
                        node->var_type = fs->type_def->var_type;
                    } else if (fs) {
                        node->var_type = fs->type;
                        node->type_def = fs->type_def ? copyAST(fs->type_def) : NULL;
                    }
                    if (pushedGenericFrame) popGenericFrame();
                    return;
                }
            }
            /* The receiver's type is not known here: it is a function's result
             * (`make().x`), or under Aether a function reads a global declared
             * below it (`fn get() -> Int { ret one.v; }` above `let one: R = ...;`),
             * whose symbol this pass has not reached. The field name is not a
             * variable, so it was reported as "identifier 'v' not in scope" (a
             * model tester's battery, 2026-12-02). Leave it to the compiler, which
             * knows the type; an unknown receiver gets its own error from the left
             * child. */
            if (!clsName) {
                if (pushedGenericFrame) popGenericFrame();
                return;
            }
        }
        /* Preserve explicit syntax while still annotating variables with their
         * declared types so later analyses (e.g. array element access) can
         * determine the base type.
         */
        const char *ident = node->token->value;
        AST *decl = findStaticDeclarationInAST(ident, node, gProgramRoot);
        if (decl && (isSelfInitializingDeclarationUse(decl, node) ||
                     (frontendIsAether() && isLocalDeclaredAfterUse(decl, node)))) {
            decl = NULL;
        }
        if (!decl && node->parent) {
            decl = findStaticDeclarationInAST(ident, node->parent, gProgramRoot);
            if (decl && (isSelfInitializingDeclarationUse(decl, node) ||
                     (frontendIsAether() && isLocalDeclaredAfterUse(decl, node)))) {
                decl = NULL;
            }
        }
        if (!decl && node->parent && node->parent->parent) {
            decl = findStaticDeclarationInAST(ident, node->parent->parent, gProgramRoot);
            if (decl && (isSelfInitializingDeclarationUse(decl, node) ||
                     (frontendIsAether() && isLocalDeclaredAfterUse(decl, node)))) {
                decl = NULL;
            }
        }
        if (!decl) {
            if (clsContext) {
                Symbol *constSym = lookupConstMember(clsContext, ident);
                if (constSym) {
                    if (constSym->value) {
                        node->var_type = constSym->value->type;
                    } else if (constSym->type != TYPE_UNKNOWN) {
                        node->var_type = constSym->type;
                    }
                    if (constSym->type_def) {
                        node->type_def = copyAST(constSym->type_def);
                    }
                    if (pushedGenericFrame) popGenericFrame();
                    return;
                }
            }
            AST *ancestor = node->parent;
            while (!decl && ancestor) {
                decl = findStaticDeclarationInAST(ident, ancestor, gProgramRoot);
                if (decl && isSelfInitializingDeclarationUse(decl, node)) {
                    decl = NULL;
                }
                if (decl && frontendIsAether() && isLocalDeclaredAfterUse(decl, node)) {
                    decl = NULL;
                }
                ancestor = ancestor->parent;
            }
        }
        if (!decl) {
            int referenceLine = node->token ? node->token->line : 0;
            AST *cursor = node->parent;
            while (!decl && cursor) {
                AST *container = cursor->parent;
                if (container && container->type == AST_COMPOUND && container->children) {
                    for (int idx = 0; idx < container->child_count; idx++) {
                        AST *child = container->children[idx];
                        if (child == cursor) {
                            for (int k = idx - 1; k >= 0 && !decl; k--) {
                                AST *sibling = container->children[k];
                                if (!sibling) continue;
                                AST *found = findDeclInCompound(sibling, ident, referenceLine);
                                if (found) {
                                    decl = found;
                                }
                                if (decl) break;
                            }
                            break;
                        }
                    }
                }
                cursor = cursor->parent;
            }
            if (!decl && frontendIsAether()) {
                decl = findVarDeclAnywhere(gProgramRoot, ident, referenceLine);
                if (decl && isSelfInitializingDeclarationUse(decl, node)) {
                    decl = NULL;
                }
                if (decl) {
                    int declLine = declarationLine(decl);
                    if (declLine > 0 && referenceLine > 0 && declLine != referenceLine) {
                        decl = NULL;
                    }
                }
            }
        }
        if (!decl) {
            AST *scope = node->parent;
            while (scope && scope->type != AST_FUNCTION_DECL && scope->type != AST_PROCEDURE_DECL) {
                scope = scope->parent;
            }
            if (scope) {
                AST *body = (scope->type == AST_FUNCTION_DECL) ? scope->extra : scope->right;
                decl = findFunctionInSubtree(body, ident);
                if (decl && (decl->type == AST_FUNCTION_DECL || decl->type == AST_PROCEDURE_DECL) && node->token) {
                    int decl_line = declarationLine(decl);
                    if (decl_line > 0 && decl_line > node->token->line) {
                        decl = NULL;
                    }
                }
            }
        }
        if (!decl) {
            ReaModuleBinding *binding = findActiveBinding(ident);
            if (binding) {
                if (pushedGenericFrame) popGenericFrame();
                return;
            }
            char lowered[MAX_SYMBOL_LENGTH * 2];
            snprintf(lowered, sizeof(lowered), "%s", ident);
            toLowerString(lowered);
            Symbol *proc_sym = lookupProcedure(lowered);
            if (proc_sym && proc_sym->is_defined) {
                if (pushedGenericFrame) popGenericFrame();
                return;
            }
            const AST *routine = proc_sym && !frontendIsAether() ? resolveSymbolAlias(proc_sym)->type_def : NULL;
            if (routine && (routine->type == AST_FUNCTION_DECL || routine->type == AST_PROCEDURE_DECL)) {
                reportFunctionAsValue(node);
                if (pushedGenericFrame) popGenericFrame();
                return;
            }
            char lowerIdent[MAX_SYMBOL_LENGTH * 2];
            snprintf(lowerIdent, sizeof(lowerIdent), "%s", ident);
            toLowerString(lowerIdent);
            Symbol *global = lookupGlobalSymbol(lowerIdent);
            if (global) {
                node->var_type = global->type;
                if (pushedGenericFrame) popGenericFrame();
                return;
            }
        }

        if (decl && decl->type == AST_ARRAY_TYPE) {
            node->type_def = decl; // of an imported array the type is all that is known
            node->var_type = TYPE_ARRAY;
        } else if (decl && decl->right) {
            node->type_def = decl->right;
            node->var_type = decl->right->var_type;
        } else if (decl && decl->type == AST_CONST_DECL) {
            node->type_def = decl->left;
            node->var_type = decl->var_type != TYPE_UNKNOWN
                                 ? decl->var_type
                                 : (decl->left ? decl->left->var_type : TYPE_UNKNOWN);
        } else {
            if (isGenericTypeName(ident)) {
                node->var_type = TYPE_UNKNOWN;
                if (pushedGenericFrame) popGenericFrame();
                return;
            }
            if (strcasecmp(ident, "myself") != 0 && strcasecmp(ident, "my") != 0) {
                const char *dot = strchr(ident, '.');
                if (dot) {
                    size_t prefix_len = (size_t)(dot - ident);
                    if (prefix_len > 0 && prefix_len < MAX_SYMBOL_LENGTH) {
                        char prefix[MAX_SYMBOL_LENGTH];
                        memcpy(prefix, ident, prefix_len);
                        prefix[prefix_len] = '\0';
                        if (findActiveBinding(prefix)) {
                            if (pushedGenericFrame) popGenericFrame();
                            return;
                        }
                    }
                }
                ReaModuleInfo *firstModule = NULL;
                ReaModuleExport *firstExport = NULL;
                int matches = countAccessibleExports(ident, gActiveBindings, &firstModule, &firstExport);
                if (matches == 1 && firstModule && firstExport) {
                    if (firstExport->kind == REA_MODULE_EXPORT_CONST && isChanged(node)) {
                        reportConstWrite(node->token->line, firstExport->name ? firstExport->name : ident,
                                         firstModule->name ? firstModule->name : "(unknown)");
                        if (pushedGenericFrame) popGenericFrame();
                        return;
                    }
                    if (firstExport->kind == REA_MODULE_EXPORT_CONST || firstExport->kind == REA_MODULE_EXPORT_VAR) {
                        char *qualified = makeQualifiedName(firstModule->name, firstExport->name);
                        if (node->token && node->token->value) {
                            free(node->token->value);
                            node->token->value = qualified;
                            node->token->length = strlen(qualified);
                        } else {
                            free(qualified);
                        }

                        node->type_def = NULL;
                        AST *typeNode = firstExport->decl ? firstExport->decl->right : NULL;
                        if (firstExport->kind == REA_MODULE_EXPORT_CONST) {
                            node->var_type = firstExport->decl ? firstExport->decl->var_type : TYPE_UNKNOWN;
                        } else {
                            node->var_type = firstExport->decl ? firstExport->decl->var_type : TYPE_UNKNOWN;
                            if (node->var_type == TYPE_UNKNOWN && typeNode) {
                                node->var_type = typeNode->var_type;
                            }
                        }
                        if (typeNode) {
                            node->type_def = copyAST(typeNode);
                        }
                        if (pushedGenericFrame) popGenericFrame();
                        return;
                    }
                    reportReaLineError(node->token->line,
                                       "identifier '%s' is not a value export.",
                                       ident);
                } else if (matches > 1) {
                    reportAmbiguousExport(node->token->line, ident);
                } else if (!frontendIsAether() && isClassName(ident)) {
                    const char *why = whyOutOfReach(ident);
                    reportReaLineError(node->token->line, "%s'%s' %s", why ? "class " : "", ident,
                                       why ? why : "is a class and not an object.");
                } else {
                    gNotInScopeUse = node;
                    reportReaNotInScope(node->token->line, ident);
                    gNotInScopeUse = NULL;
                }
                pascal_semantic_error_count++;
            }
        }

        if (decl && (decl->type == AST_VAR_DECL || decl->type == AST_CONST_DECL)) {
            AST *decl_func = findEnclosingFunction(decl);
            AST *use_func = findEnclosingFunction(node);
            if (decl_func == use_func) {
                AST *decl_scope = findEnclosingCompound(decl);
                AST *use_scope = findEnclosingCompound(node);
                if (decl_scope && use_scope && decl_scope == use_scope) {
                    int decl_line = declarationLine(decl);
                    if (decl_line > 0 && decl_line > node->token->line) {
                        Symbol *global = lookupGlobalSymbol(ident);
                        if (global) {
                            node->var_type = global->type;
                            node->type_def = global->type_def;
                            decl = NULL;
                        } else {
                            ReaModuleInfo *firstModule = NULL;
                            ReaModuleExport *firstExport = NULL;
                            int matches = countAccessibleExports(ident, gActiveBindings, &firstModule, &firstExport);
                            if (matches == 1 && firstModule && firstExport &&
                                (firstExport->kind == REA_MODULE_EXPORT_CONST || firstExport->kind == REA_MODULE_EXPORT_VAR)) {
                                char *qualified = makeQualifiedName(firstModule->name, firstExport->name);
                                if (node->token && node->token->value) {
                                    free(node->token->value);
                                    node->token->value = qualified;
                                    node->token->length = strlen(qualified);
                                } else {
                                    free(qualified);
                                }
                                node->type_def = NULL;
                                AST *typeNode = firstExport->decl ? firstExport->decl->right : NULL;
                                node->var_type = firstExport->decl ? firstExport->decl->var_type : TYPE_UNKNOWN;
                                if (node->var_type == TYPE_UNKNOWN && typeNode) {
                                    node->var_type = typeNode->var_type;
                                }
                                if (typeNode) {
                                    node->type_def = copyAST(typeNode);
                                }
                                decl = NULL;
                            } else if (matches > 1) {
                                reportAmbiguousExport(node->token->line, ident);
                            } else {
                                gNotInScopeUse = node;
                    reportReaNotInScope(node->token->line, ident);
                    gNotInScopeUse = NULL;
                            }
                            pascal_semantic_error_count++;
                        }
                    }
                }
            }
        }

        if (decl && (decl->type == AST_FUNCTION_DECL || decl->type == AST_PROCEDURE_DECL)) {
            AST *enclosing = findEnclosingFunction(decl);
            bool partOfCall = false;
            AST *parent = node->parent;
            if (parent && parent->type == AST_PROCEDURE_CALL && parent->token && node->token &&
                parent->token->value && node->token->value &&
                strcasecmp(parent->token->value, node->token->value) == 0) {
                partOfCall = true;
            }
            if (!partOfCall && enclosing && closureCapturesOuterScope(decl)) {
                reportReaLineError(node->token->line,
                                   "closure captures a local value that would escape its lifetime.");
                pascal_semantic_error_count++;
            } else if (!partOfCall && !frontendIsAether()) {
                reportFunctionAsValue(node);
            }
        }
    }

    if (node->type == AST_FIELD_ACCESS) {
        if (handleModuleFieldAccess(node)) {
            if (node->type != AST_FIELD_ACCESS) {
                validateNodeInternal(node, clsContext);
            }
            if (pushedGenericFrame) popGenericFrame();
            return;
        }
        if (!frontendIsAether()) {
            seen = node->left;
            validateNodeInternal(node->left, clsContext);
        }
        const char *cls = resolveExprClass(node->left, clsContext);
        if (cls) {
            ClassInfo *ci = lookupClass(cls);
            const char *fname = node->right && node->right->token ? node->right->token->value : NULL;
            if (!ci && fname && !frontendIsAether()) {
                if (!isWrongType(cls)) reportNoMember(node->right->token->line, "field", fname);
                if (pushedGenericFrame) popGenericFrame();
                return;
            }
            if (ci) {
                Symbol *fs = lookupField(ci, fname);
                if (!fs) {
                    noteUnknownField(node, fname, cls);
                } else if (fs->is_const && fs->value) {
                    becomeLiteral(node, fs->value);
                } else if (fs->type_def) {
                    node->var_type = fs->type_def->var_type;
                    node->type_def = copyAST(fs->type_def);
                }
            }
        }
    } else if (node->type == AST_PROCEDURE_CALL) {
        if (handleModuleCall(node) && node->left) { // the module has no such function, which has been said
            if (pushedGenericFrame) popGenericFrame();
            return;
        }
        if (!frontendIsAether() && node->left && node->child_count > 0 && node->children[0] == node->left) {
            seen = node->left;
            validateNodeInternal(node->left, clsContext);
        }
        bool isUnknown = false; // and reported: no need to count what it is given
        bool qualifiedModuleCallResolved = false;
        if (!node->left && node->token && node->token->value) {
            const char *dot = strchr(node->token->value, '.');
            if (dot) {
                size_t prefixLen = (size_t)(dot - node->token->value);
                if (prefixLen > 0 && prefixLen < MAX_SYMBOL_LENGTH) {
                    char prefix[MAX_SYMBOL_LENGTH];
                    memcpy(prefix, node->token->value, prefixLen);
                    prefix[prefixLen] = '\0';
                    const char *member = dot + 1;
                    ReaModuleBinding *binding = findActiveBinding(prefix);
                    if (binding && binding->module) {
                        ReaModuleExport *exp = findModuleExport(binding->module, member);
                        /* The module's own call of a function it keeps to itself, named by
                         * qualifyOwnCalls(). */
                        AST *own = !exp ? ownModuleFunction(binding->module, member, node) : NULL;
                        if (own) {
                            node->type_def = NULL;
                            if (own->type == AST_FUNCTION_DECL) {
                                node->var_type = own->var_type;
                                node->type_def = own->right ? copyAST(own->right) : NULL;
                            } else {
                                node->var_type = TYPE_VOID;
                            }
                            qualifiedModuleCallResolved = true;
                        } else if (!exp) {
                            reportReaLineError(node->token->line,
                                               "'%s' is not exported from module '%s'.",
                                               member,
                                               binding->module->name ? binding->module->name : "(unknown)");
                            pascal_semantic_error_count++;
                        } else if (exp->kind == REA_MODULE_EXPORT_FUNCTION || exp->kind == REA_MODULE_EXPORT_PROCEDURE) {
                            char *qualified = makeQualifiedName(binding->module->name, exp->name);
                            free(node->token->value);
                            node->token->value = qualified;
                            node->token->length = strlen(qualified);
                            node->type_def = NULL;
                            if (exp->kind == REA_MODULE_EXPORT_FUNCTION && exp->decl) {
                                node->var_type = exp->decl->var_type;
                                node->type_def = exp->decl->right ? copyAST(exp->decl->right) : NULL;
                            } else {
                                node->var_type = TYPE_VOID;
                            }
                            qualifiedModuleCallResolved = true;
                        } else {
                            reportReaLineError(node->token->line,
                                               "'%s' is not callable.",
                                               node->token->value);
                            pascal_semantic_error_count++;
                        }
                    }
                }
            }
        }
        AST *callDecl = NULL;
        if (node->token && node->token->value) {
            callDecl = findStaticDeclarationInAST(node->token->value, node, gProgramRoot);
            if (!callDecl) {
                callDecl = findGlobalFunctionDecl(node->token->value);
            }
            for (AST *scope = findEnclosingFunction(node); !callDecl && scope; scope = findEnclosingFunction(scope)) {
                callDecl = findFunctionInSubtree(getFunctionBody(scope), node->token->value);
                if (frontendIsAether()) break;
            }
            // One in a block outside of all functions
            if (!callDecl && !frontendIsAether() && strchr(node->token->value, '@')) {
                callDecl = findFunctionInSubtree(gProgramRoot, node->token->value);
            }
            if (callDecl && (callDecl->type == AST_FUNCTION_DECL || callDecl->type == AST_PROCEDURE_DECL)) {
                AST *decl_scope = findEnclosingCompound(callDecl);
                AST *use_scope = findEnclosingCompound(node);
                if (decl_scope && use_scope && decl_scope == use_scope) {
                    int decl_line = declarationLine(callDecl);
                    if (decl_line > 0 && decl_line > node->token->line) {
                        Symbol *global = lookupGlobalSymbol(node->token->value);
                        if (!global) {
                            reportReaNotInScope(node->token->line, node->token->value);
                            pascal_semantic_error_count++;
                        }
                    }
                }
            }
            AST *enclosing = findEnclosingFunction(node);
            if (enclosing) {
                AST *body = getFunctionBody(enclosing);
                AST *nested = findFunctionInSubtree(body, node->token->value);
                if (nested && nested != enclosing) {
                    AST *decl_scope = findEnclosingCompound(nested);
                    AST *use_scope = findEnclosingCompound(node);
                    if (decl_scope && use_scope && decl_scope == use_scope) {
                        int decl_line = declarationLine(nested);
                        if (decl_line > 0 && decl_line > node->token->line) {
                            reportReaNotInScope(node->token->line, node->token->value);
                            pascal_semantic_error_count++;
                        }
                    }
                }
            }
        }
        /* Rea's old `Class_method(obj)`. Aether never had it: there `shelf_size` beside
         * a type `Shelf` is an ordinary name, and it may be another file's. */
        if (!callDecl && !node->left && node->token && node->token->value && node->i_val == 0 &&
            !frontendIsAether()) {
            const char *us = strchr(node->token->value, '_');
            if (us) {
                size_t cls_len = (size_t)(us - node->token->value);
                char cls[MAX_SYMBOL_LENGTH];
                if (cls_len < sizeof(cls)) {
                    memcpy(cls, node->token->value, cls_len);
                    cls[cls_len] = '\0';
                    if (lookupClass(cls)) {
                        reportReaLineError(node->token->line,
                                           "Legacy method call '%s' is no longer supported; use instance.%s() instead",
                                           node->token->value, us + 1);
                        pascal_semantic_error_count++;
                    }
                }
            }
        }
        if (!callDecl && !node->left && node->token && node->token->value &&
            !qualifiedModuleCallResolved && node->i_val != 1) {
            ReaModuleInfo *firstModule = NULL;
            ReaModuleExport *firstExport = NULL;
            int matches = countAccessibleExports(node->token->value, gActiveBindings, &firstModule, &firstExport);
            if (matches > 1) {
                reportAmbiguousExport(node->token->line, node->token->value);
                pascal_semantic_error_count++;
            } else if (matches == 1 && firstModule && firstExport) {
                if (firstExport->kind == REA_MODULE_EXPORT_FUNCTION ||
                    firstExport->kind == REA_MODULE_EXPORT_PROCEDURE) {
                    char *qualified = makeQualifiedName(firstModule->name, firstExport->name);
                    free(node->token->value);
                    node->token->value = qualified;
                    node->token->length = strlen(qualified);
                    node->type_def = NULL;
                    if (firstExport->kind == REA_MODULE_EXPORT_FUNCTION && firstExport->decl) {
                        node->var_type = firstExport->decl->var_type;
                        node->type_def = firstExport->decl->right ? copyAST(firstExport->decl->right) : NULL;
                    } else {
                        node->var_type = TYPE_VOID;
                    }
                    qualifiedModuleCallResolved = true;
                } else {
                    reportReaLineError(node->token->line,
                                       "'%s' is not callable.",
                                       node->token->value);
                    pascal_semantic_error_count++;
                }
            } else if (!isBuiltin(node->token->value)) {
                if (!frontendIsAether() && clsContext && lookupMethod(clsContext, node->token->value)) {
                    reportReaLineError(node->token->line, "'%s' is a method of this class: call it as 'my.%s(...)'.",
                                       node->token->value, node->token->value);
                } else {
                    reportReaNotInScope(node->token->line, node->token->value);
                }
                pascal_semantic_error_count++;
                isUnknown = true;
            }
        }
        if (node->i_val == 1) {
            /* super constructor/method call already has implicit 'myself' */
            if (node->token && node->token->value && !strchr(node->token->value, '.')) {
                const char *pname = node->token->value;
                size_t ln = strlen(pname) + 1 + strlen(pname) + 1;
                char *m = (char*)malloc(ln);
                if (m) {
                    snprintf(m, ln, "%s.%s", pname, pname);
                    free(node->token->value);
                    node->token->value = m;
                    node->token->length = strlen(m);
                }
            }
            if (!frontendIsAether() && node->token && node->token->value) {
                const char *method = strrchr(node->token->value, '.') + 1;
                char parent[MAX_SYMBOL_LENGTH];
                snprintf(parent, sizeof(parent), "%.*s", (int)(method - 1 - node->token->value), node->token->value);
                ClassInfo *ci = lookupClass(parent);
                if (ci && !lookupMethod(ci, method)) {
                    isUnknown = true;
                    pascal_semantic_error_count++;
                    if (strcasecmp(method, parent) == 0) {
                        reportReaLineError(node->token->line, "class '%s' has no constructor of its own that 'super(...)' could call.",
                                           parent);
                    } else {
                        reportReaLineError(node->token->line, "Unknown method '%s' on class '%s'.", method, parent);
                    }
                }
            }
        } else if (node->left) {
            const char *cls = resolveExprClass(node->left, clsContext);
            const char *name = node->token ? node->token->value : NULL;
            if (cls && name) {
                const char *method = name;
                const char *us = strchr(name, '.');
                bool already = false;
                if (us && strncasecmp(name, cls, (size_t)(us - name)) == 0) {
                    method = us + 1;
                    already = true;
                }
                ClassInfo *ci = lookupClass(cls);
                if (ci) {
                    Symbol *ms = lookupMethod(ci, method);
                    if (!ms && !frontendIsAether() && !lookupField(ci, method)) {
                        isUnknown = true;
                        const char *owner = ownerOfStatic(cls, method);
                        if (owner) {
                            reportReaLineError(node->token->line, "'%s' is static and belongs to no object: write '%s.%s(...)'.",
                                               method, owner, method);
                        } else if (!hasWrongAncestor(cls)) {
                            reportReaLineError(node->token->line, "Unknown method '%s' on class '%s'.", method, cls);
                        }
                        pascal_semantic_error_count++;
                    } else if (!already && (ms || cls)) {
                        size_t ln = strlen(cls) + 1 + strlen(name) + 1;
                        char *m = (char*)malloc(ln);
                        if (m) {
                            snprintf(m, ln, "%s.%s", cls, name);
                            free(node->token->value);
                            node->token->value = m;
                            node->token->length = strlen(m);
                        }
                    }
                } else if (!frontendIsAether() && !isBuiltin(method) &&
                           !(strcasecmp(cls, "str") == 0 &&
                             (strcasecmp(method, "insert") == 0 || strcasecmp(method, "remove") == 0))) {
                    // `s.length()` is `length(s)`, and a string has two methods, which the compiler knows
                    isUnknown = true;
                    if (!isWrongType(cls)) reportNoMember(node->token->line, "method", method);
                }
            }
            if (node->child_count > 0 && node->children[0] &&
                node->children[0]->type == AST_VARIABLE &&
                node->children[0]->token && node->children[0]->token->value &&
                (strcasecmp(node->children[0]->token->value, "myself") == 0 ||
                 strcasecmp(node->children[0]->token->value, "my") == 0)) {
                /*
                 * The parser places the receiver both as `left` and as the first
                 * child argument.  Using the same node in both locations leads to
                 * double-free errors when the AST is destroyed.  Instead of
                 * discarding the child (which would make the argument list empty),
                 * keep a separate copy so the call still receives the receiver as
                 * its first argument.
                 */
                AST *recv_copy = copyAST(node->left);
                if (recv_copy) {
                    node->children[0] = recv_copy;
                    recv_copy->parent = node;
                }
            }
        } else if (frontendIsAether() && currentClass && node->token) { // in Rea a bare name never means a method
            Symbol *sym = lookupMethod(currentClass, node->token->value);
            if (sym && sym->type_def && sym->type_def->token && sym->type_def->token->value) {
                const char *fullname = sym->type_def->token->value;
                size_t ln = strlen(fullname) + 1;
                char *m = (char*)malloc(ln);
                if (m) {
                    memcpy(m, fullname, ln);
                    free(node->token->value);
                    node->token->value = m;
                    node->token->length = ln - 1;
                }

                bool firstIsMyself = false;
                if (node->child_count > 0 && node->children[0] &&
                    node->children[0]->type == AST_VARIABLE &&
                    node->children[0]->token && node->children[0]->token->value &&
                    (strcasecmp(node->children[0]->token->value, "myself") == 0 ||
                     strcasecmp(node->children[0]->token->value, "my") == 0)) {
                    firstIsMyself = true;
                }

                if (!firstIsMyself && node->i_val == 0) {
                    Token *selfTok = newToken(TOKEN_IDENTIFIER, "myself", node->token ? node->token->line : 0, 0);
                    AST *selfVar = newASTNode(AST_VARIABLE, selfTok);
                    selfVar->var_type = TYPE_POINTER;
                    addChild(node, NULL);
                    for (int i = node->child_count - 1; i > 0; i--) {
                        node->children[i] = node->children[i - 1];
                        if (node->children[i]) node->children[i]->parent = node;
                    }
                    node->children[0] = selfVar;
                    selfVar->parent = node;
                    setLeft(node, selfVar);
                } else if (firstIsMyself && node->i_val == 0) {
                    setLeft(node, node->children[0]);
                }
            }
        }

        if (node->token && node->token->value) {
            char lower[MAX_SYMBOL_LENGTH];
            strncpy(lower, node->token->value, sizeof(lower) - 1);
            lower[sizeof(lower) - 1] = '\0';
            for (int i = 0; lower[i]; i++) {
                lower[i] = (char)tolower((unsigned char)lower[i]);
            }

            Symbol *procSym = lookupRoutineFrom(node, lower);
            if (procSym && procSym->is_alias && procSym->real_symbol) {
                procSym = procSym->real_symbol;
            }

            if (!procSym && callDecl && !frontendIsAether() && !node->left &&
                (callDecl->type == AST_CONST_DECL ||
                 (callDecl->type == AST_VAR_DECL && callDecl->right && callDecl->right->type != AST_PROC_PTR_TYPE))) {
                reportReaLineError(node->token->line, "'%s' is not a function.", node->token->value);
                pascal_semantic_error_count++;
            } else if (procSym && procSym->type_def && procSym->type_def->is_forward_decl && !node->left &&
                       !frontendIsAether() && !isUnknown) {
                const Token *announced = procSym->type_def->token;
                reportReaLineError(node->token->line, "function '%s' is declared on line %d, but its body is missing.",
                                   announced ? announced->value : node->token->value, announced ? announced->line : 0);
                pascal_semantic_error_count++;
            } else if (procSym && procSym->type_def && !frontendIsAether()) {
                /* A built-in function has no parameters that could be counted, and `callDecl` may be a variable. */
                bool own = qualifiedModuleCallResolved ||
                           (callDecl && (callDecl->type == AST_FUNCTION_DECL || callDecl->type == AST_PROCEDURE_DECL));
                if (!isUnknown && (own || countFunctionParams(procSym->type_def) > 0)) {
                    checkArguments(node, procSym->type_def, node->left || node->i_val == 1 ? 1 : 0, own ? callDecl : NULL);
                }
            } else if (procSym && procSym->type_def) {
                AST *decl = procSym->type_def;
                int totalParams = countFunctionParams(decl);
                if (totalParams > 0) {
                    int implicitCount = 0;
                    AST *firstParam = getFunctionParam(decl, 0);
                    if (paramIsImplicitSelf(firstParam)) {
                        implicitCount = 1;
                    }

                    /* A method, with its record as the first value: the compiler counted the
                     * record too and gave no code ("'acc.add' expects 2 argument(s) but 1 were
                     * provided."). A method of this file has its own check before. Not a method with a
                     * result: a wrong call of one stops only when it is reached, so it may run. */
                    /* An extension method (`fn f(self: T, by: Int)`: no v-table slot,
                     * where a method declared in its type has one) is checked whatever
                     * it returns: `c.f(2, 3)` passed its values shifted, and `c.f()`
                     * stopped uncoded (Aether D149). */
                    bool extensionMethod = !decl->is_virtual;
                    if (implicitCount == 1 && node->left && node->child_count > 0 &&
                        (decl->type == AST_PROCEDURE_DECL || decl->var_type == TYPE_VOID || extensionMethod) &&
                        node->children[0] == node->left && node->child_count != totalParams) {
                        AST *last = getFunctionParam(decl, totalParams - 1);
                        const char *method = strrchr(node->token->value, '.');
                        if (!(last && last->left)) {
                            reportReaLineError(node->token->line,
                                               "%s arguments for '%s': it takes %d, and this call gives %d.",
                                               node->child_count < totalParams ? "Not enough" : "Too many",
                                               method ? method + 1 : node->token->value, totalParams - 1,
                                               node->child_count - 1);
                            pascal_semantic_error_count++;
                        }
                    }

                    if (implicitCount == 0) {
                        int explicitParams = totalParams;
                        int providedArgs = node->child_count;

                        int optionalCount = 0;
                        for (int idx = totalParams - 1; idx >= implicitCount; idx--) {
                            AST *paramDecl = getFunctionParam(decl, idx);
                            if (paramDecl && paramDecl->left) {
                                optionalCount++;
                            } else {
                                break;
                            }
                        }

                        int requiredArgs = explicitParams - optionalCount;
                        if (providedArgs < requiredArgs || providedArgs > explicitParams) {
                            /* The names say which value is missing or extra. */
                            char names[256];
                            size_t used = 0;
                            names[0] = '\0';
                            for (int idx = 0; idx < totalParams && used < sizeof(names) - 1; idx++) {
                                AST *paramDecl = getFunctionParam(decl, idx);
                                AST *var = paramDecl && paramDecl->child_count > 0 ? paramDecl->children[0] : NULL;
                                int w = snprintf(names + used, sizeof(names) - used, "%s%s", used ? ", " : "",
                                                 var && var->token && var->token->value ? var->token->value : "?");
                                if (w > 0) used += (size_t)w;
                            }
                            reportReaLineError(node->token->line,
                                               "%s arguments for '%s': it takes %d (%s), and this call gives %d.",
                                               providedArgs < requiredArgs ? "Not enough" : "Too many",
                                               node->token->value, explicitParams, names, providedArgs);
                            pascal_semantic_error_count++;
                        } else if (providedArgs < explicitParams) {
                            for (int idx = providedArgs; idx < explicitParams; idx++) {
                                AST *paramDecl = getFunctionParam(decl, idx);
                                if (!paramDecl || !paramDecl->left) break;
                                AST *defaultExpr = copyAST(paramDecl->left);
                                if (!defaultExpr) continue;
                                addChild(node, defaultExpr);
                            }
                        }
                    }
                }
            }
        }
    } else if (node->type == AST_NEW) {
        /* `new T(args)` plus an optional record-literal initializer
         * `new T { field: value, ... }`. The constructor arguments live in
         * `children`; the field initializers live in `extra` as an AST_COMPOUND of
         * AST_ASSIGN(left = bare field-name AST_VARIABLE, right = value). Validate
         * the constructor args and each initializer VALUE, but deliberately skip the
         * field-name variable nodes -- they name record members, not in-scope
         * identifiers, so feeding them to the generic AST_VARIABLE check would raise
         * spurious 'not in scope' errors. Returning here also avoids the default
         * recursion that would otherwise walk those field-name nodes. */
        if (!frontendIsAether()) checkConstruction(node);
        for (int i = 0; i < node->child_count; i++) {
            if (node->children[i]) validateNodeInternal(node->children[i], clsContext);
        }
        if (node->extra && node->extra->type == AST_COMPOUND) {
            const ClassInfo *made = frontendIsAether() || !node->token ? NULL : lookupClass(node->token->value);
            for (int i = 0; i < node->extra->child_count; i++) {
                AST *fieldAssign = node->extra->children[i];
                const Token *field = fieldAssign && fieldAssign->left ? fieldAssign->left->token : NULL;
                if (made && field && !lookupField((ClassInfo *)made, field->value)) {
                    noteUnknownField(fieldAssign->left, field->value, made->name);
                }
                if (fieldAssign && fieldAssign->right) {
                    validateNodeInternal(fieldAssign->right, clsContext);
                }
            }
        }
        if (pushedGenericFrame) popGenericFrame();
        return;
    } else if (node->type == AST_ARRAY_ACCESS) {
        if (node->left) validateNodeInternal(astOwnLeft(node), clsContext);
        for (int i = 0; i < node->child_count; i++) {
            if (node->children[i]) validateNodeInternal(node->children[i], clsContext);
        }
        if (node->right) validateNodeInternal(node->right, clsContext);
        if (node->extra) validateNodeInternal(node->extra, clsContext);

        AST *baseType = node->left ? node->left->type_def : NULL;
        for (int i = 0; i < node->child_count && baseType; i++) {
            if (baseType->type == AST_ARRAY_TYPE) {
                baseType = baseType->right;
            } else {
                baseType = NULL;
            }
        }
        if (!baseType) {
            const char *cls = resolveExprClass(node->left, clsContext);
            if (cls) {
                Token *tok = newToken(TOKEN_IDENTIFIER, cls,
                                       node->token ? node->token->line : 0, 0);
                AST *typeRef = newASTNode(AST_TYPE_REFERENCE, tok);
                setTypeAST(typeRef, TYPE_RECORD);
                AST *ptrType = newASTNode(AST_POINTER_TYPE, NULL);
                setRight(ptrType, typeRef);
                setTypeAST(ptrType, TYPE_POINTER);
                node->type_def = ptrType;
            }
            setTypeAST(node, TYPE_POINTER);
            return;
        }
        AST *elemType = copyAST(baseType);
        setTypeAST(node, baseType->var_type);
        if (node->var_type == TYPE_RECORD || node->var_type == TYPE_VOID ||
            node->var_type == TYPE_UNKNOWN || baseType->type == AST_TYPE_REFERENCE ||
            baseType->type == AST_RECORD_TYPE) {
            AST *ptrType = newASTNode(AST_POINTER_TYPE, NULL);
            setRight(ptrType, elemType);
            setTypeAST(ptrType, TYPE_POINTER);
            node->type_def = ptrType;
            setTypeAST(node, TYPE_POINTER);
        } else {
            node->type_def = elemType;
        }
        return;
    }

    ClassInfo *recurseContext = clsContext;
    if (node->type == AST_TYPE_DECL && node->left && node->left->type == AST_RECORD_TYPE &&
        node->token && node->token->value) {
        ClassInfo *declClass = lookupClass(node->token->value);
        if (declClass) {
            recurseContext = declClass;
        }
    }

    if (node->left && node->left != seen) validateNodeInternal(astOwnLeft(node), recurseContext);
    if (node->right) validateNodeInternal(node->right, recurseContext);
    if (node->extra) validateNodeInternal(node->extra, recurseContext);
    for (int i = 0; i < node->child_count; i++) {
        if (!seen || node->children[i] != seen) validateNodeInternal(node->children[i], recurseContext);
    }

    if (pushedGenericFrame) popGenericFrame();
}

/* ------------------------------------------------------------------------- */
/*  Public entry                                                             */
/* ------------------------------------------------------------------------- */

/* ------------------------------------------------------------------------- */
/*  Rea: whether a value fits where it goes                                  */
/* ------------------------------------------------------------------------- */

typedef enum { FITS_ANYWHERE, IS_NUMBER, IS_REAL, IS_BOOL, IS_CHAR, IS_TEXT, IS_NIL, IS_OBJECT, IS_ARRAY, IS_OTHER } ValueKind;

static ValueKind kindOfVarType(VarType type) {
    if (type == TYPE_BOOLEAN) return IS_BOOL;
    if (isPascalCharType(type)) return IS_CHAR;
    if (isPascalStringType(type)) return IS_TEXT;
    if (isRealType(type)) return IS_REAL;
    if (isIntlikeType(type)) return IS_NUMBER;
    if (type == TYPE_ARRAY) return IS_ARRAY;
    if (type == TYPE_NIL) return IS_NIL;
    return type == TYPE_FILE || type == TYPE_MEMORYSTREAM ? IS_OTHER : FITS_ANYWHERE;
}

/* The class that a type names, or NULL. */
static const char *classOfType(const AST *type) {
    if (type && type->type == AST_POINTER_TYPE) type = type->right;
    const char *name = type && type->type == AST_TYPE_REFERENCE && type->token ? type->token->value : NULL;
    return name && lookupClass(name) ? name : NULL;
}

static ValueKind kindOfType(const AST *type) {
    if (!type) return FITS_ANYWHERE;
    if (type->type == AST_ARRAY_TYPE) return IS_ARRAY;
    if (classOfType(type)) return IS_OBJECT;
    return type->type == AST_POINTER_TYPE ? FITS_ANYWHERE : kindOfVarType(type->var_type);
}

static AST *resultTypeHere(AST *call) {
    char name[MAX_SYMBOL_LENGTH];
    lowerCopy(call->token->value, name);
    const Symbol *sym = resolveSymbolAlias(lookupRoutineFrom(call, name));
    const AST *routine = sym ? sym->type_def : NULL;
    return routine && routine->type == AST_FUNCTION_DECL ? routine->right : NULL;
}

/* What `value` is, as far as it can be told: FITS_ANYWHERE says that it cannot. */
static ValueKind kindOfValue(AST *value) {
    if (!value || astNoRoomFor(value)) return FITS_ANYWHERE;
    switch (value->type) {
        case AST_NIL: return IS_NIL;
        case AST_NEW: return IS_OBJECT;
        case AST_ARRAY_LITERAL: return IS_ARRAY;
        case AST_NUMBER:
        case AST_STRING:
        case AST_BOOLEAN: return kindOfVarType(value->var_type);
        case AST_ASSIGN: return kindOfValue(value->left);
        case AST_TERNARY: {
            ValueKind one = kindOfValue(value->right);
            return one == kindOfValue(value->extra) ? one : FITS_ANYWHERE;
        }
        case AST_UNARY_OP:
            return value->token && value->token->type == TOKEN_NOT ? IS_BOOL : kindOfValue(value->left);
        case AST_BINARY_OP: {
            ValueKind left = kindOfValue(value->left), right = kindOfValue(value->right);
            switch (value->token ? value->token->type : TOKEN_UNKNOWN) {
                case TOKEN_EQUAL: case TOKEN_NOT_EQUAL: case TOKEN_LESS: case TOKEN_LESS_EQUAL:
                case TOKEN_GREATER: case TOKEN_GREATER_EQUAL: return IS_BOOL;
                case TOKEN_SLASH: return left == IS_NUMBER || left == IS_REAL ? IS_REAL : FITS_ANYWHERE;
                case TOKEN_AND: case TOKEN_OR:
                    if (value->var_type == TYPE_BOOLEAN) return IS_BOOL;
                    break;
                case TOKEN_PLUS:
                    if (left == IS_TEXT || right == IS_TEXT) return IS_TEXT;
                    break;
                default: break;
            }
            if (left == IS_NUMBER && right == IS_NUMBER) return IS_NUMBER;
            bool numbers = (left == IS_NUMBER || left == IS_REAL) && (right == IS_NUMBER || right == IS_REAL);
            return numbers ? IS_REAL : FITS_ANYWHERE;
        }
        case AST_PROCEDURE_CALL: {
            if (!value->token || !value->token->value) return FITS_ANYWHERE;
            const AST *result = resultTypeHere(value);
            return result ? kindOfType(result) : value->type_def ? kindOfType(value->type_def) : kindOfVarType(value->var_type);
        }
        case AST_ARRAY_ACCESS: {
            // A row of an array with more places than are given here
            const AST *of = value->left ? value->left->type_def : NULL;
            if (of && of->type == AST_ARRAY_TYPE && of->child_count > value->child_count) return IS_ARRAY;
        }
        // fall through
        case AST_VARIABLE:
        case AST_FIELD_ACCESS:
            return value->type_def ? kindOfType(value->type_def) : value->var_type == TYPE_ARRAY ? FITS_ANYWHERE
                                                                 : kindOfVarType(value->var_type);
        default: return FITS_ANYWHERE;
    }
}

static bool isAbove(const char *cls, const char *other) {
    for (const ClassInfo *ci = lookupClass(other); ci; ci = ci->parent) {
        if (strcasecmp(ci->name, cls) == 0) return true;
    }
    return false;
}

/* What a message calls a value: "a string", "an object of class 'Dog'". */
static const char *calledValue(AST *value, ClassInfo *cls, char *text, size_t size) {
    static const char *const kNames[] = {"?", "a whole number", "a real number", "a bool", "a character", "a string", "nil",
                                         "an object", "an array", "a file or a memory stream"};
    ValueKind kind = kindOfValue(value);
    const char *of = kind == IS_OBJECT ? resolveExprClass(value, cls) : NULL;
    const AST *type = kind == IS_ARRAY && value->type != AST_ARRAY_LITERAL ? value->type_def : NULL;
    if (type && type->type == AST_ARRAY_TYPE && type->right) snprintf(text, size, "an array of %s", typeName(type->right));
    else if (of) snprintf(text, size, "an object of class '%s'", of);
    else snprintf(text, size, "%s", kNames[kind]);
    return text;
}

static bool kindFits(ValueKind to, ValueKind from) {
    if (to == FITS_ANYWHERE || from == FITS_ANYWHERE || to == from) return true;
    switch (to) {
        case IS_NUMBER: case IS_REAL: case IS_BOOL: return from == IS_NUMBER || from == IS_REAL || from == IS_BOOL || from == IS_CHAR;
        case IS_CHAR: return from == IS_TEXT || from == IS_NUMBER || from == IS_REAL || from == IS_BOOL;
        case IS_TEXT: return from == IS_CHAR;
        case IS_OBJECT: return from == IS_NIL;
        case IS_OTHER: return from == IS_NIL;
        default: return false;
    }
}

/* What the value `item` of a list that goes into an array of `type` has to be: a list in a list is a row of it. */
static const AST *elementOrRow(const AST *type, AST *item) {
    return kindOfValue(item) == IS_ARRAY && kindOfType(type->right) != IS_ARRAY ? type : type->right;
}

/* The type of what is assigned to, or NULL if it cannot be told. */
static const AST *typeOfTarget(const AST *target) {
    const AST *of = target->type == AST_ARRAY_ACCESS && target->left ? target->left->type_def : NULL;
    if (target->type == AST_ARRAY_ACCESS && (!of || of->type != AST_ARRAY_TYPE)) return NULL;
    if (of && of->child_count > target->child_count) return of; // a row
    return target->type_def;
}

/* Whether what is declared as `type` takes `value`. An object may also be one of a class above, whose object may be
 * of this class all the same. */
static bool typeTakes(const AST *type, AST *value, ClassInfo *cls) {
    ValueKind to = kindOfType(type), from = kindOfValue(value);
    // `int a[]` may hold rows, `[[1, 2], [3, 4]]`, and then a[1] is one
    if (to == IS_ARRAY && value->type == AST_ARRAY_ACCESS) return true;
    if (!kindFits(to, from)) return false;
    if (to == IS_OBJECT && from == IS_OBJECT) {
        const char *wanted = classOfType(type), *is = resolveExprClass(value, cls);
        if (!is || !lookupClass(is) || hasWrongAncestor(wanted) || hasWrongAncestor(is)) return true;
        return isAbove(wanted, is) || isAbove(is, wanted);
    }
    if (to == IS_ARRAY && value->type == AST_ARRAY_LITERAL) {
        for (int i = 0; type->type == AST_ARRAY_TYPE && i < value->child_count; i++) {
            if (!typeTakes(elementOrRow(type, value->children[i]), value->children[i], cls)) return false;
        }
    } else if (to == IS_ARRAY && value->type_def && value->type_def->type == AST_ARRAY_TYPE) {
        ValueKind holds = kindOfType(type->right), held = kindOfType(value->type_def->right);
        return kindFits(holds, held);
    }
    return true;
}

static int lineOfValue(AST *value, int line) {
    int at = lineOfTree(value);
    return at > 0 ? at : line;
}

static const char *nameOfTarget(const AST *target, char *text, size_t size) {
    const char *name = target->token ? target->token->value : NULL;
    if (target->type == AST_FIELD_ACCESS) name = target->right && target->right->token ? target->right->token->value : NULL;
    if (target->type == AST_ARRAY_ACCESS) return target->left ? nameOfTarget(target->left, text, size) : "";
    const char *dot = name && strchr(name, '$') ? strchr(name, '.') : NULL;
    if (dot) name = dot + 1; // a module's `Shape.count` needs no module in front of it
    snprintf(text, size, "%s", name ? name : "");
    return text;
}

static const char *namedType(const AST *type, char *text, size_t size) {
    if (type->type == AST_ARRAY_TYPE) snprintf(text, size, "an array of %s", type->right ? typeName(type->right) : "?");
    else snprintf(text, size, "%s", typeName(type));
    return text;
}

static void reportMisfit(int line, const char *what, const char *name, const AST *type, AST *value, ClassInfo *cls) {
    char wants[MAX_SYMBOL_LENGTH + 32], is[MAX_SYMBOL_LENGTH + 32];
    if (value->type == AST_ARRAY_LITERAL && type->type == AST_ARRAY_TYPE) {
        for (int i = 0; i < value->child_count; i++) {
            const AST *wanted = elementOrRow(type, value->children[i]);
            if (typeTakes(wanted, value->children[i], cls)) continue;
            if (wanted == type) {
                reportMisfit(line, what, name, type, value->children[i], cls);
                return;
            }
            reportReaLineError(lineOfValue(value->children[i], line), "'%s' holds %s, and value %d here is %s.",
                               strncmp(name, "__rea_list_", 11) == 0 ? "for" : name,
                               namedType(type->right, wants, sizeof(wants)), i + 1,
                               calledValue(value->children[i], cls, is, sizeof(is)));
            pascal_semantic_error_count++;
            return;
        }
    }
    reportReaLineError(lineOfValue(value, line), "'%s' %s %s, and this value is %s.", name, what,
                       namedType(type, wants, sizeof(wants)), calledValue(value, cls, is, sizeof(is)));
    pascal_semantic_error_count++;
}

static void checkArgumentTypes(AST *call, const AST *routine, int receiver, ClassInfo *cls) {
    int hidden = paramIsImplicitSelf(getFunctionParam((AST *)routine, 0)) ? 1 : 0;
    char written[MAX_SYMBOL_LENGTH];
    nameOfCall(call, written, sizeof(written));
    const char *dot = strchr(written, '$') ? strchr(written, '.') : NULL, *name = dot ? dot + 1 : written;
    for (int i = receiver; i < call->child_count; i++) {
        const AST *param = getFunctionParam((AST *)routine, i - receiver + hidden);
        AST *value = call->children[i];
        if (!param || !param->right || !value || typeTakes(param->right, value, cls)) continue;
        if (param->left && !typeTakes(param->right, param->left, cls)) continue; // the default, which is reported there
        const Token *of = param->child_count > 0 && param->children[0] ? param->children[0]->token : NULL;
        char wants[MAX_SYMBOL_LENGTH + 32], is[MAX_SYMBOL_LENGTH + 32], which[32] = "this value";
        const AST *type = param->right;
        namedType(type, wants, sizeof(wants));
        while (value->type == AST_ARRAY_LITERAL && type->type == AST_ARRAY_TYPE) { // which one of a list
            int wrong = 0;
            while (wrong < value->child_count && typeTakes(elementOrRow(type, value->children[wrong]), value->children[wrong], cls)) wrong++;
            if (wrong >= value->child_count) break;
            type = elementOrRow(type, value->children[wrong]);
            value = value->children[wrong];
            snprintf(which, sizeof(which), "value %d of this list", wrong + 1);
        }
        reportReaLineError(lineOfValue(value, call->token->line), "'%s' takes %s for '%s', and %s is %s.", name, wants,
                           of && of->value ? of->value : "", which, calledValue(value, cls, is, sizeof(is)));
        pascal_semantic_error_count++;
    }
}

/* A string or an array is neither true nor false. */
static void checkCondition(AST *value, ClassInfo *cls, int line) {
    ValueKind kind = kindOfValue(value);
    if (kind != IS_TEXT && kind != IS_ARRAY && kind != IS_OTHER) return;
    char is[MAX_SYMBOL_LENGTH + 32];
    reportReaLineError(lineOfValue(value, line), "a condition is a bool, a number or an object, and this value is %s.",
                       calledValue(value, cls, is, sizeof(is)));
    pascal_semantic_error_count++;
}

/* The operands of `op`, which `+=` and the like have too. */
static void checkOperands(const Token *op, AST *left, AST *right, bool logical, ClassInfo *cls) {
    ValueKind l = kindOfValue(left), r = kindOfValue(right);
    int line = op->line;
    if (logical) {
        checkCondition(left, cls, line);
        checkCondition(right, cls, line);
        return;
    }
    bool wrong = false;
    AST *culprit = right;
    switch (op->type) {
        case TOKEN_EQUAL: case TOKEN_NOT_EQUAL: case TOKEN_LESS: case TOKEN_LESS_EQUAL: case TOKEN_GREATER: case TOKEN_GREATER_EQUAL:
            // A character is compared with strings and with numbers
            wrong = l != FITS_ANYWHERE && r != FITS_ANYWHERE && !kindFits(l, r) && !kindFits(r, l);
            if ((l == IS_TEXT && r != IS_TEXT && r != IS_CHAR && r != FITS_ANYWHERE) ||
                (r == IS_TEXT && l != IS_TEXT && l != IS_CHAR && l != FITS_ANYWHERE)) wrong = true;
            if (l == IS_OTHER || r == IS_OTHER) wrong = false;
            if (wrong) {
                char one[MAX_SYMBOL_LENGTH + 32], other[MAX_SYMBOL_LENGTH + 32];
                reportReaLineError(line, "%s cannot be compared with %s.", calledValue(left, cls, one, sizeof(one)),
                                   calledValue(right, cls, other, sizeof(other)));
                pascal_semantic_error_count++;
            }
            return;
        case TOKEN_PLUS:
            if (l >= IS_NIL) culprit = left;
            wrong = l >= IS_NIL || r >= IS_NIL;
            break;
        case TOKEN_AND: case TOKEN_OR: case TOKEN_XOR: case TOKEN_SHL: case TOKEN_SHR:
            if (l == IS_REAL || r == IS_REAL) { // which have no bits to work on
                if (l == IS_REAL) culprit = left;
                wrong = true;
                break;
            }
            // fall through
        case TOKEN_MINUS: case TOKEN_MUL: case TOKEN_SLASH: case TOKEN_INT_DIV: case TOKEN_MOD:
            if (l >= IS_TEXT) culprit = left;
            wrong = l >= IS_TEXT || r >= IS_TEXT;
            break;
        default: return;
    }
    if (!wrong) return;
    char is[MAX_SYMBOL_LENGTH + 32];
    reportReaLineError(line, "'%s' does not work with %s.", op->value ? op->value : "", calledValue(culprit, cls, is, sizeof(is)));
    pascal_semantic_error_count++;
}

/* Runs when all names and types are known and nothing else is wrong. */
static void checkTypes(AST *node, ClassInfo *cls, AST *routine) {
    if (!node || astNoRoomFor(node)) return;
    char name[MAX_SYMBOL_LENGTH * 2];
    switch (node->type) {
        case AST_FUNCTION_DECL:
        case AST_PROCEDURE_DECL: {
            const char *dot = node->token && node->token->value ? strchr(node->token->value, '.') : NULL;
            routine = node;
            if (dot) {
                char of[MAX_SYMBOL_LENGTH];
                snprintf(of, sizeof(of), "%.*s", (int)(dot - node->token->value), node->token->value);
                cls = lookupClass(of);
            }
            break;
        }
        case AST_VAR_DECL:
            if (node->left && node->right && node->child_count > 0 && node->children[0]->token) {
                nameOfTarget(node->children[0], name, sizeof(name));
                if (!typeTakes(node->right, node->left, cls)) {
                    reportMisfit(node->children[0]->token->line, "is", name, node->right, node->left, cls);
                } else if (!routine && kindOfType(node->right) == IS_NUMBER && kindOfValue(node->left) == IS_REAL) {
                    // Outside of functions nothing else cuts a real: `int(value)`
                    int line = node->children[0]->token->line;
                    AST *whole = newASTNode(AST_PROCEDURE_CALL, newToken(TOKEN_IDENTIFIER, "int", line, 0));
                    setTypeAST(whole, TYPE_INT64);
                    addChild(whole, node->left);
                    setLeft(node, whole);
                }
            }
            break;
        case AST_ASSIGN:
            if (node->token && node->token->type != TOKEN_ASSIGN) {
                checkOperands(node->token, node->left, node->right, false, cls);
                if (node->token->type == TOKEN_PLUS && kindOfValue(node->right) == IS_TEXT &&
                    !kindFits(kindOfValue(node->left), IS_TEXT)) {
                    char is[MAX_SYMBOL_LENGTH + 32];
                    reportReaLineError(node->token->line, "'%s' is %s, and with '+=' it would be a string.",
                                       nameOfTarget(node->left, name, sizeof(name)), calledValue(node->left, cls, is, sizeof(is)));
                    pascal_semantic_error_count++;
                }
            } else if (node->left && node->right && typeOfTarget(node->left) && !typeTakes(typeOfTarget(node->left), node->right, cls)) {
                const char *holds = node->left->type == AST_ARRAY_ACCESS ? "holds" : "is";
                reportMisfit(node->token ? node->token->line : 0, holds, nameOfTarget(node->left, name, sizeof(name)),
                             typeOfTarget(node->left), node->right, cls);
            } else if (node->left && node->right && !node->left->type_def && node->left->type != AST_ARRAY_ACCESS &&
                       !kindFits(kindOfValue(node->left), kindOfValue(node->right))) {
                char is[MAX_SYMBOL_LENGTH + 32];
                reportReaLineError(node->token ? node->token->line : 0, "'%s' is %s, and this value is %s.",
                                   nameOfTarget(node->left, name, sizeof(name)), reaKindName(node->left->var_type),
                                   calledValue(node->right, cls, is, sizeof(is)));
                pascal_semantic_error_count++;
            }
            break;
        case AST_RETURN:
            if (node->left && routine && routine->type == AST_FUNCTION_DECL && routine->right &&
                !typeTakes(routine->right, node->left, cls)) {
                AST called = {.type = AST_VARIABLE, .token = routine->token};
                nameOfTarget(&called, name, sizeof(name));
                const char *own = strrchr(name, '.');
                reportMisfit(node->token ? node->token->line : 0, "returns", own ? own + 1 : name, routine->right, node->left, cls);
            }
            break;
        case AST_PROCEDURE_CALL:
            if (node->token && node->token->value && strncmp(node->token->value, "__", 2) != 0) {
                char lower[MAX_SYMBOL_LENGTH];
                lowerCopy(node->token->value, lower);
                const Symbol *sym = resolveSymbolAlias(lookupRoutineFrom(node, lower));
                if (sym && sym->type_def && countFunctionParams(sym->type_def) > 0) {
                    checkArgumentTypes(node, sym->type_def, node->left || node->i_val == 1 ? 1 : 0, cls);
                }
            }
            break;
        case AST_NEW: {
            ClassInfo *made = node->token && node->token->value ? lookupClass(node->token->value) : NULL;
            lowerCopy(made ? made->name : "", name);
            const Symbol *own = made && made->methods ? hashTableLookup(made->methods, name) : NULL;
            if (own && own->type_def) checkArgumentTypes(node, own->type_def, 0, cls);
            for (int i = 0; made && node->extra && i < node->extra->child_count; i++) {
                const AST *set = node->extra->children[i];
                const Token *field = set && set->left ? set->left->token : NULL;
                const Symbol *known = field ? lookupField(made, field->value) : NULL;
                if (known && known->type_def && set->right && !typeTakes(known->type_def, set->right, cls)) {
                    reportMisfit(field->line, "is", field->value, known->type_def, set->right, cls);
                }
            }
            for (int i = 0; i < node->child_count; i++) checkTypes(node->children[i], cls, routine);
            for (int i = 0; node->extra && i < node->extra->child_count; i++) {
                if (node->extra->children[i]) checkTypes(node->extra->children[i]->right, cls, routine);
            }
            return;
        }
        case AST_IF:
        case AST_WHILE:
        case AST_TERNARY:
            checkCondition(node->left, cls, node->token ? node->token->line : 0);
            break;
        case AST_UNARY_OP:
            if (node->token && node->token->type == TOKEN_NOT) checkCondition(node->left, cls, node->token->line);
            else if (node->token && kindOfValue(node->left) >= IS_TEXT) {
                char is[MAX_SYMBOL_LENGTH + 32];
                reportReaLineError(node->token->line, "'%s' does not work with %s.", node->token->value,
                                   calledValue(node->left, cls, is, sizeof(is)));
                pascal_semantic_error_count++;
            }
            break;
        case AST_BINARY_OP:
            if (node->token) {
                const char *op = node->token->value ? node->token->value : "";
                // `s++` is (s += 1) - 1
                bool plus = node->token->type == TOKEN_PLUS;
                const AST *before = node->left && node->left->type == AST_ASSIGN ? node->left : NULL;
                if (before && before->token && before->token->type == (plus ? TOKEN_MINUS : TOKEN_PLUS) &&
                    (plus || node->token->type == TOKEN_MINUS) && node->right && node->right->type == AST_NUMBER &&
                    kindOfValue(node->left) == IS_TEXT) {
                    reportReaLineError(node->token->line, "'%s' does not work with a string.", plus ? "--" : "++");
                    pascal_semantic_error_count++;
                    return;
                }
                checkOperands(node->token, node->left, node->right, strcmp(op, "&&") == 0 || strcmp(op, "||") == 0, cls);
            }
            break;
        case AST_ARRAY_ACCESS:
            for (int i = 0; i < node->child_count; i++) {
                ValueKind index = kindOfValue(node->children[i]);
                if (index != IS_TEXT && index < IS_NIL) continue; // a real is cut
                char is[MAX_SYMBOL_LENGTH + 32];
                reportReaLineError(lineOfValue(node->children[i], 0), "the place in '%s' is a whole number, and this value is %s.",
                                   nameOfTarget(node, name, sizeof(name)), calledValue(node->children[i], cls, is, sizeof(is)));
                pascal_semantic_error_count++;
            }
            break;
        case AST_TYPE_DECL:
            return;
        default:
            break;
    }
    checkTypes(astOwnLeft(node), cls, routine);
    checkTypes(node->right, cls, routine);
    checkTypes(node->extra, cls, routine);
    for (int i = 0; i < node->child_count; i++) {
        if (node->children[i] != node->left) checkTypes(node->children[i], cls, routine);
    }
}

static void analyzeProgramWithBindings(AST *root, ReaModuleBindingList *bindings) {
    if (!root) return;
    ReaModuleBindingList *previous = gActiveBindings;
    gActiveBindings = bindings;
    gProgramRoot = root;
    /* Imports for `root` are fully loaded by the time we get here (both call
     * sites run collectImportBindings() first), so class/record types an
     * imported module exports are now in the type table. Var decls whose
     * type names an imported class -- parsed before that class was known --
     * are still bare AST_TYPE_REFERENCE/TYPE_UNKNOWN nodes; re-run the same
     * fixup parseRea() uses for same-file forward class refs so it also
     * catches ones that only resolve after module loading. Function/procedure
     * parameter and return types need the same treatment, but live in a
     * disconnected procedure_table snapshot rather than the tree walked above
     * -- see resolveForwardClassRefsInProcedureTable(). */
    reaResolveForwardClassRefs(root);
    resolveForwardClassRefsInProcedureTable();
    resetClosureRegistry();
    // In a module's file all functions bear the module's name in their table
    const AST *module = gImportingModulePath ? findModuleNode(root) : NULL;
    const char *moduleName = module && module->token ? module->token->value : NULL;
    if (!frontendIsAether()) {
        settleTypes(root, false);
        refreshRoutineCopies(root, procedure_table, moduleName);
        // Whatever else there is to say of a type declared twice may be about the other one
        if (gTypeDeclaredTwice) {
            gActiveBindings = previous;
            return;
        }
    }
    collectClasses(root);
    collectMethods(root);
    linkParents();
    if (checkAncestors()) {
        assignVTableSlots();
        checkOverrides();
        if (!frontendIsAether()) checkFieldsDeclaredAgain();
        addInheritedMethodAliases();
        if (!frontendIsAether()) refreshProcedureMethodCopies();
        analyzeClosureCaptures(root);
        validateNodeInternal(root, NULL);
        refreshProcedureMethodCopies();
        if (!frontendIsAether()) refreshRoutineCopies(root, procedure_table, moduleName);
        if (!frontendIsAether() && pascal_semantic_error_count == 0) {
            annotateTypes(root, NULL, root);
            checkTypes(root, NULL, NULL);
        }
    }
    destroyClosureRegistry();
    /* class_table is intentionally NOT freed here: this function runs once
     * per loaded module and once more for the main program within a single
     * compilation, and class/record types declared in a module must remain
     * resolvable (via lookupClass()) while later units -- including the main
     * program -- are analyzed. It is freed once per compilation by
     * reaSemanticResetState(). */
    gActiveBindings = previous;
}

void reaPerformSemanticAnalysis(AST *root) {
    if (!root) return;
    gLastNotInScopeLine = -1;
    clearMissingNames();
    gLastNotInScopeCount = 0;
    gLastUnknownFieldLine = -1;
    gLastUnknownFieldCount = 0;
    gLastUnknownFieldModule = NULL;
    gBareAssignCount = 0;
    gLastTypeNameLine = 0;
    ensureReaSymbolTables();
    flattenDeclarationCompounds(root);
    gMainProgramRoot = root;
    ReaModuleBindingList mainBindings = {0};
    AST *decls = getDeclsCompound(root);
    AST *stmts = NULL;
    if (decls && decls->parent && decls->parent->child_count > 1) {
        stmts = decls->parent->children[1];
    } else if (root && root->type == AST_PROGRAM && root->right && root->right->child_count > 1) {
        stmts = root->right->children[1];
    }
    if (stmts) {
        // No additional processing needed for statements when collecting module bindings.
    }
    collectImportBindings(decls, &mainBindings);
    collectImportBindings(stmts, &mainBindings);
    if (decls) {
        for (int i = 0; i < decls->child_count; i++) {
            AST *child = decls->children[i];
            (void)child;
        }
    }
    if (!frontendIsAether()) {
        ReaModuleInfo *own = noteOwnModule(root, &mainBindings);
        if (!gModuleMissing) settleNamesOf(root, &mainBindings);
        registerModuleInternalProcedures(own);
        registerModuleExports(own);
    }
    if (!gModuleMissing) analyzeProgramWithBindings(root, &mainBindings);
    freeBindingList(&mainBindings);
    clearGenericTypeState();
    freeDirStack();
    free(gReaSourcePath);
    gReaSourcePath = NULL;
}

int reaGetLoadedModuleCount(void) {
    return gLoadedModuleCount;
}

AST *reaGetModuleAST(int index) {
    if (index < 0 || index >= gLoadedModuleCount) return NULL;
    ReaModuleInfo *info = gLoadedModules[index];
    return info ? info->ast : NULL;
}

const char *reaGetModulePath(int index) {
    if (index < 0 || index >= gLoadedModuleCount) return NULL;
    ReaModuleInfo *info = gLoadedModules[index];
    return info ? info->path : NULL;
}

const char *reaGetModuleName(int index) {
    if (index < 0 || index >= gLoadedModuleCount) return NULL;
    ReaModuleInfo *info = gLoadedModules[index];
    return info ? info->name : NULL;
}

char *reaResolveImportPath(const char *path) {
    bool exists = false;
    char *resolved = resolveModulePath(path, &exists);
    if (!resolved) {
        return NULL;
    }
    if (!exists) {
        free(resolved);
        return NULL;
    }
    return resolved;
}

void reaSemanticResetState(void) {
    clearModuleCache();
    clearEnvImportPaths();
    clearGenericTypeState();
    free(gReaSourcePath);
    gReaSourcePath = NULL;
    freeDirStack();
    freeClassTable();
    clearDeclaredTypes();
    gActiveBindings = NULL;
    gProgramRoot = NULL;
    gModuleMissing = false;
}
