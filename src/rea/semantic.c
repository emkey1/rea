#include "rea/semantic.h"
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
    }

    if (frontendIsAether() && gImportingModulePath) {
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
        int at = -1, declAt = -1;
        for (int i = 0; i < scope->child_count; i++) {
            if (scope->children[i] == child) at = i;
            if (scope->children[i] == decl) declAt = i;
        }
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
    if (!node) return NULL;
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
    AST *found = findLocalNamed(node->left, name, root);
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

static void reportReaNotInScope(int line, const char *ident) {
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

    if (frontendIsAether() && gImportingModulePath) {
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

static char *readFileContents(const char *path, size_t *outLen) {
    if (outLen) *outLen = 0;
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        if (frontendIsAether()) {
            return NULL;
        }
        if (noteFailedModulePathOnce(path)) {
            fprintf(stderr, "Error: unable to open module '%s'.\n", path);
            pascal_semantic_error_count++;
        }
        return NULL;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        fprintf(stderr, "Error: unable to seek module '%s'.\n", path);
        pascal_semantic_error_count++;
        return NULL;
    }
    long len = ftell(fp);
    if (len < 0) {
        fclose(fp);
        fprintf(stderr, "Error: unable to determine size of module '%s'.\n", path);
        pascal_semantic_error_count++;
        return NULL;
    }
    rewind(fp);
    char *buffer = (char*)malloc((size_t)len + 1);
    if (!buffer) {
        fclose(fp);
        fprintf(stderr, "Memory allocation failure loading module '%s'.\n", path);
        EXIT_FAILURE_HANDLER();
    }
    size_t readCount = fread(buffer, 1, (size_t)len, fp);
    fclose(fp);
    if (readCount != (size_t)len) {
        free(buffer);
        fprintf(stderr, "Error: unable to read module '%s'.\n", path);
        pascal_semantic_error_count++;
        return NULL;
    }
    buffer[len] = '\0';
    if (outLen) *outLen = (size_t)len;
    return buffer;
}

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

static void registerModuleInternalProcedures(ReaModuleInfo *module) {
    if (!module || !module->module_node) return;
    AST *decls = getDeclsCompound(module->module_node);
    if (!decls) return;
    for (int i = 0; i < decls->child_count; i++) {
        AST *decl = decls->children[i];
        if (!decl) continue;
        if (decl->type == AST_FUNCTION_DECL || decl->type == AST_PROCEDURE_DECL) {
            ensureModuleProcedureSymbol(module, decl);
        }
    }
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
    if (module && module->in_progress) return;
    const char *modName = module && module->name ? module->name : "(unknown)";
    if (!frontendIsAether()) {
        fprintf(stderr, "L%d: '%s' is not exported from module '%s'.\n", line, member, modName);
        return;
    }
    reportReaLineError(line, "'%s' is not exported from module '%s'.", member, modName);
    if (module && module->export_count > 0) {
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
    for (int i = 0; i < decls->child_count; i++) {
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
         * reports a false "identifier not in scope". */
        if (child->type == AST_MODULE) {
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
static AST *ownModuleFunction(const ReaModuleInfo *module, const char *name);
static void registerModuleExports(ReaModuleInfo *module);
static void analyzeProgramWithBindings(AST *root, ReaModuleBindingList *bindings);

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
                if (!mod) continue;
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

static AST *ownModuleFunction(const ReaModuleInfo *module, const char *name) {
    return module ? topLevelFunction(getDeclsCompound(module->module_node), name) : NULL;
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
    if (!node) return;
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
    AST *first = node->child_count > 0 ? node->children[0] : NULL;
    if (node->left && node->left != first) qualifyOwnCalls(node->left, moduleDecls, moduleName);
    if (node->right) qualifyOwnCalls(node->right, moduleDecls, moduleName);
    if (node->extra) qualifyOwnCalls(node->extra, moduleDecls, moduleName);
    for (int i = 0; i < node->child_count; i++) {
        qualifyOwnCalls(node->children[i], moduleDecls, moduleName);
    }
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
                fprintf(stderr, "Cyclic module dependency detected involving '%s'.\n", existing->path ? existing->path : path);
            }
            pascal_semantic_error_count++;
        }
        return existing;
    }

    size_t sourceLen = 0;
    char *source = readFileContents(resolved, &sourceLen);
    if (!source) {
        free(resolved);
        return NULL;
    }

    int was_parsing_library = reaFrontendIsParsingLibraryFile();
    reaFrontendSetParsingLibraryFile(1);
    const char *previousReportPath = reaFrontendSwapReportPath(resolved);
    char *previousConstants = frontendIsAether() ? reaDupString(compilerGetConstantScope()) : NULL;
    if (frontendIsAether()) compilerSetConstantScope(resolved);
    AST *ast = reaFrontendParseSource(source);
    reaFrontendSwapReportPath(previousReportPath);
    reaFrontendSetParsingLibraryFile(was_parsing_library);
    if (!ast) {
        if (frontendIsAether()) compilerSetConstantScope(previousConstants);
        free(previousConstants);
        gModuleLoadBroken = true;
        free(source);
        free(resolved);
        return NULL;
    }

    if (!verifyASTLinks(ast, NULL)) {
        fprintf(stderr, "AST verification failed while parsing module '%s'.\n", resolved);
        if (frontendIsAether()) compilerSetConstantScope(previousConstants);
        free(previousConstants);
        pascal_semantic_error_count++;
        gModuleLoadBroken = true;
        freeAST(ast);
        free(source);
        free(resolved);
        return NULL;
    }

    annotateTypes(ast, NULL, ast);

    AST *moduleNode = findModuleNode(ast);
    if (!moduleNode || !moduleNode->token || !moduleNode->token->value) {
        if (frontendIsAether()) {
            fprintf(stderr, "%s:1: [IMP-001] module file '%s' has no `mod Name { ... }` block: a "
                            "module wraps its exports in one.\n", resolved, path);
        } else {
            fprintf(stderr, "Module file '%s' does not contain a module declaration.\n", resolved);
        }
        if (frontendIsAether()) compilerSetConstantScope(previousConstants);
        free(previousConstants);
        pascal_semantic_error_count++;
        gModuleLoadBroken = true;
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

    registerModuleInternalProcedures(info);
    if (frontendIsAether()) qualifyOwnCalls(decls, decls, info->name);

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
    const char *importerReportPath = frontendIsAether() ? reaFrontendSwapReportPath(info->path) : NULL;
    if (frontendIsAether()) gImportingModulePath = info->path;
    analyzeProgramWithBindings(ast, &moduleBindings);
    gImportingModulePath = importingModulePath;
    if (frontendIsAether()) reaFrontendSwapReportPath(importerReportPath);
    if (pushed_dir) {
        popModuleDir();
    }

    info->processed = true;
    info->in_progress = false;

    registerModuleExports(info);
    if (frontendIsAether()) moveModuleInfoLast(info);
    if (frontendIsAether()) compilerSetConstantScope(previousConstants);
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
                    Value v = evaluateCompileTimeValue(decl->left);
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

static ReaModuleInfo *moduleFromExpression(AST *expr) {
    if (!expr) return NULL;
    if (expr->type == AST_VARIABLE && expr->token && expr->token->value) {
        ReaModuleBinding *binding = findActiveBinding(expr->token->value);
        if (binding) return binding->module;
    }
    return NULL;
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
    if (node->type_def) {
        freeAST(node->type_def);
        node->type_def = NULL;
    }
    node->type_def = typeDef ? copyAST(typeDef) : NULL;
    node->child_count = 0;
    if (node->children) {
        free(node->children);
        node->children = NULL;
        node->child_capacity = 0;
    }
}

/* `K = 5;` on a const, here or in a module. */
static void reportConstWrite(int line, const char *name, const char *module) {
    pascal_semantic_error_count++;
    if (!frontendIsAether()) {
        fprintf(stderr, "L%d: cannot assign to constant '%s%s%s'.\n", line,
                module ? module : "", module ? "." : "", name);
        return;
    }
    reportReaLineError(line, "cannot assign to constant '%s%s%s'.",
                       module ? module : "", module ? "." : "", name);
    if (module) {
        fprintf(stderr, "hint: copy it into a variable first, `let v = %s.%s;`, and change the copy.\n",
                module, name);
    } else {
        fprintf(stderr, "hint: a `const` never changes: declare it with `let` if it must.\n");
    }
}

static bool handleModuleFieldAccess(AST *node) {
    if (!node || node->type != AST_FIELD_ACCESS) return false;
    ReaModuleInfo *module = moduleFromExpression(node->left);
    if (!module) return false;
    const char *member = (node->right && node->right->token) ? node->right->token->value : NULL;
    if (!member) return false;
    ReaModuleExport *exp = findModuleExport(module, member);
    if (!exp) {
        reportNotExported(node->token ? node->token->line
                                      : (node->right && node->right->token ? node->right->token->line : 0),
                          module, member);
        return true;
    }

    if (exp->kind == REA_MODULE_EXPORT_CONST && node->parent && node->parent->type == AST_ASSIGN &&
        node->parent->left == node && frontendIsAether()) {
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
        if (frontendIsAether()) {
            reportReaLineError(node->token ? node->token->line : 0,
                               "member '%s' is not a value exported from module '%s'.", member, moduleName);
            if (exp->kind == REA_MODULE_EXPORT_FUNCTION || exp->kind == REA_MODULE_EXPORT_PROCEDURE) {
                fprintf(stderr, "hint: it is a function: call it, `%s.%s(...)`.\n", moduleName, member);
            }
        } else {
            fprintf(stderr, "L%d: member '%s' is not a value exported from module '%s'.\n",
                    node->token ? node->token->line : 0, member, moduleName);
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
    ReaModuleInfo *module = moduleFromExpression(node->left);
    if (!module) return false;
    const char *member = node->token ? node->token->value : NULL;
    if (!member && node->right && node->right->token) {
        member = node->right->token->value;
    }
    if (!member) return false;
    ReaModuleExport *exp = findModuleExport(module, member);
    /* A module may name its own private function in full; it was refused with no
     * message, as the exports of a module still loading are not listed. */
    ReaModuleExport own = {0};
    AST *ownDecl = !exp && frontendIsAether() && module->in_progress ? ownModuleFunction(module, member) : NULL;
    if (ownDecl) {
        own.name = ownDecl->token->value;
        own.kind = ownDecl->type == AST_FUNCTION_DECL ? REA_MODULE_EXPORT_FUNCTION : REA_MODULE_EXPORT_PROCEDURE;
        own.decl = ownDecl;
        exp = &own;
    }
    if (!exp || (exp->kind != REA_MODULE_EXPORT_FUNCTION && exp->kind != REA_MODULE_EXPORT_PROCEDURE)) {
        reportNotExported(node->token ? node->token->line : 0, module, member);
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
    if (node->type_def) {
        freeAST(node->type_def);
        node->type_def = NULL;
    }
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

static AST *createNumberLiteral(long long value, VarType type, int line) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%lld", value);
    Token *tok = newToken(TOKEN_INTEGER_CONST, buf, line, 0);
    AST *node = newASTNode(AST_NUMBER, tok);
    node->i_val = (int)value;
    setTypeAST(node, type);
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

static void appendStatementsFromBlock(AST *target, AST *block) {
    if (!target || !block) return;
    if (block->type == AST_COMPOUND) {
        for (int i = 0; i < block->child_count; i++) {
            AST *child = block->children[i];
            if (!child) continue;
            block->children[i] = NULL;
            addChild(target, child);
        }
        block->child_count = 0;
        freeAST(block);
    } else {
        addChild(target, block);
    }
}

static AST *desugarMatchNode(AST *match);
static AST *desugarTryNode(AST *node, VarType currentFunctionType);
static AST *desugarThrowNode(AST *node, VarType currentFunctionType);
static AST *desugarNode(AST *node, VarType currentFunctionType);
static void ensureExceptionGlobals(AST *root);

static AST *desugarMatchNode(AST *match) {
    if (!match) return NULL;
    AST *expr = match->left;
    match->left = NULL;
    int line = expr && expr->token ? expr->token->line : 0;

    char valueName[64];
    char handledName[64];
    snprintf(valueName, sizeof(valueName), "__rea_match_val_%d", gMatchTempCounter);
    snprintf(handledName, sizeof(handledName), "__rea_match_handled_%d", gMatchTempCounter);
    gMatchTempCounter++;

    VarType valueType = expr ? expr->var_type : TYPE_INT64;
    AST *valueTypeNode = cloneTypeForVar(valueType, expr ? expr->type_def : NULL, line);
    if (!valueTypeNode) {
        valueTypeNode = cloneTypeForVar(TYPE_INT64, NULL, line);
        valueType = TYPE_INT64;
    }

    Token *valueTok = newToken(TOKEN_IDENTIFIER, valueName, line, 0);
    AST *valueVar = newASTNode(AST_VARIABLE, valueTok);
    setTypeAST(valueVar, valueTypeNode ? valueTypeNode->var_type : valueType);
    if (valueTypeNode) {
        valueVar->type_def = copyAST(valueTypeNode);
    }
    AST *valueDecl = newASTNode(AST_VAR_DECL, NULL);
    addChild(valueDecl, valueVar);
    setRight(valueDecl, valueTypeNode);
    setTypeAST(valueDecl, valueVar->var_type);
    setLeft(valueDecl, expr);

    Token *handledTok = newToken(TOKEN_IDENTIFIER, handledName, line, 0);
    AST *handledVar = newASTNode(AST_VARIABLE, handledTok);
    setTypeAST(handledVar, TYPE_BOOLEAN);
    AST *handledTypeNode = cloneTypeForVar(TYPE_BOOLEAN, NULL, line);
    AST *handledDecl = newASTNode(AST_VAR_DECL, NULL);
    addChild(handledDecl, handledVar);
    setRight(handledDecl, handledTypeNode);
    setTypeAST(handledDecl, TYPE_BOOLEAN);
    setLeft(handledDecl, createBooleanLiteral(false, line));

    AST *result = newASTNode(AST_COMPOUND, NULL);
    addChild(result, valueDecl);
    addChild(result, handledDecl);

    for (int i = 0; i < match->child_count; i++) {
        AST *branch = match->children[i];
        if (!branch) continue;
        AST *pattern = branch->left;
        AST *guard = branch->extra;
        AST *body = branch->right;
        branch->left = NULL;
        branch->extra = NULL;
        branch->right = NULL;

        int branchLine = pattern && pattern->token ? pattern->token->line : line;
        AST *patternBlock = newASTNode(AST_COMPOUND, NULL);

        bool bindsName = pattern && pattern->type == AST_PATTERN_BINDING;
        if (bindsName) {
            Token *bindingTok = pattern->token;
            pattern->token = NULL;
            AST *bindingVar = newASTNode(AST_VARIABLE, bindingTok);
            setTypeAST(bindingVar, valueVar->var_type);
            AST *bindingTypeNode = cloneTypeForVar(valueVar->var_type, valueVar->type_def, bindingTok ? bindingTok->line : branchLine);
            AST *bindingDecl = newASTNode(AST_VAR_DECL, NULL);
            addChild(bindingDecl, bindingVar);
            setRight(bindingDecl, bindingTypeNode);
            setTypeAST(bindingDecl, valueVar->var_type);
            AST *matchRef = createVarRef(valueName, valueVar->var_type, valueVar->type_def, bindingTok ? bindingTok->line : branchLine);
            setLeft(bindingDecl, matchRef);
            addChild(patternBlock, bindingDecl);
            freeAST(pattern);
            pattern = NULL;
        }

        AST *condition = NULL;
        if (bindsName) {
            condition = createBooleanLiteral(true, branchLine);
        } else if (pattern) {
            int condLine = pattern->token ? pattern->token->line : branchLine;
            Token *eqTok = newToken(TOKEN_EQUAL, "=", condLine, 0);
            AST *matchRef = createVarRef(valueName, valueVar->var_type, valueVar->type_def, condLine);
            AST *cond = newASTNode(AST_BINARY_OP, eqTok);
            setLeft(cond, matchRef);
            setRight(cond, pattern);
            setTypeAST(cond, TYPE_BOOLEAN);
            condition = cond;
        } else {
            condition = createBooleanLiteral(true, branchLine);
        }

        AST *handledAssign = createAssignment(createVarRef(handledName, TYPE_BOOLEAN, NULL, branchLine),
                                              createBooleanLiteral(true, branchLine),
                                              branchLine);

        if (guard) {
            AST *guardBlock = newASTNode(AST_COMPOUND, NULL);
            addChild(guardBlock, handledAssign);
            appendStatementsFromBlock(guardBlock, body);
            AST *guardIf = newASTNode(AST_IF, NULL);
            setLeft(guardIf, guard);
            setRight(guardIf, guardBlock);
            addChild(patternBlock, guardIf);
        } else {
            addChild(patternBlock, handledAssign);
            appendStatementsFromBlock(patternBlock, body);
        }

        Token *notTok = newToken(TOKEN_NOT, "not", branchLine, 0);
        AST *notHandled = newASTNode(AST_UNARY_OP, notTok);
        setLeft(notHandled, createVarRef(handledName, TYPE_BOOLEAN, NULL, branchLine));
        setTypeAST(notHandled, TYPE_BOOLEAN);

        AST *patternIf = newASTNode(AST_IF, NULL);
        setLeft(patternIf, condition);
        setRight(patternIf, patternBlock);

        AST *outerBlock = newASTNode(AST_COMPOUND, NULL);
        addChild(outerBlock, patternIf);

        AST *outerIf = newASTNode(AST_IF, NULL);
        setLeft(outerIf, notHandled);
        setRight(outerIf, outerBlock);
        addChild(result, outerIf);

        freeAST(branch);
    }

    AST *defaultBlock = match->extra;
    match->extra = NULL;
    if (defaultBlock) {
        Token *notTok = newToken(TOKEN_NOT, "not", line, 0);
        AST *notHandled = newASTNode(AST_UNARY_OP, notTok);
        setLeft(notHandled, createVarRef(handledName, TYPE_BOOLEAN, NULL, line));
        setTypeAST(notHandled, TYPE_BOOLEAN);
        AST *defaultBody = newASTNode(AST_COMPOUND, NULL);
        appendStatementsFromBlock(defaultBody, defaultBlock);
        AST *defaultIf = newASTNode(AST_IF, NULL);
        setLeft(defaultIf, notHandled);
        setRight(defaultIf, defaultBody);
        addChild(result, defaultIf);
    }

    if (match->children) {
        free(match->children);
    }
    match->child_count = 0;
    match->child_capacity = 0;
    free(match);
    return result;
}

static AST *desugarTryNode(AST *node, VarType currentFunctionType) {
    if (!node) return NULL;
    AST *tryBlock = node->left;
    AST *catchNode = node->right;
    node->left = NULL;
    node->right = NULL;

    AST *result = newASTNode(AST_COMPOUND, NULL);

    AST *pendingReset = createAssignment(createVarRef("__rea_exc_pending", TYPE_BOOLEAN, NULL, 0),
                                         createBooleanLiteral(false, 0),
                                         0);
    addChild(result, pendingReset);

    if (tryBlock) {
        appendStatementsFromBlock(result, tryBlock);
    }

    AST *catchDecl = NULL;
    AST *catchBody = NULL;
    if (catchNode) {
        catchDecl = catchNode->left;
        catchBody = catchNode->right;
        catchNode->left = NULL;
        catchNode->right = NULL;
        freeAST(catchNode);
    }

    AST *ifBody = newASTNode(AST_COMPOUND, NULL);
    if (catchDecl) {
        AST *valueRef = createVarRef("__rea_exc_value", TYPE_INT64, NULL, 0);
        setLeft(catchDecl, valueRef);
        addChild(ifBody, catchDecl);
    }
    AST *clearPending = createAssignment(createVarRef("__rea_exc_pending", TYPE_BOOLEAN, NULL, 0),
                                         createBooleanLiteral(false, 0),
                                         0);
    addChild(ifBody, clearPending);
    appendStatementsFromBlock(ifBody, catchBody);

    AST *condition = createVarRef("__rea_exc_pending", TYPE_BOOLEAN, NULL, 0);
    AST *catchIf = newASTNode(AST_IF, NULL);
    setLeft(catchIf, condition);
    setRight(catchIf, ifBody);
    addChild(result, catchIf);

    free(node);
    return result;
}

static AST *desugarThrowNode(AST *node, VarType currentFunctionType) {
    if (!node) return NULL;
    int line = node->i_val;
    AST *expr = node->left;
    node->left = NULL;

    AST *result = newASTNode(AST_COMPOUND, NULL);

    AST *setPending = createAssignment(createVarRef("__rea_exc_pending", TYPE_BOOLEAN, NULL, line),
                                       createBooleanLiteral(true, line),
                                       line);
    addChild(result, setPending);

    AST *valueExpr = expr ? expr : createNumberLiteral(0, TYPE_INT64, line);
    AST *setValue = createAssignment(createVarRef("__rea_exc_value", TYPE_INT64, NULL, line),
                                     valueExpr,
                                     line);
    addChild(result, setValue);

    Token *retTok = newToken(TOKEN_RETURN, "return", line, 0);
    AST *ret = newASTNode(AST_RETURN, retTok);
    AST *retValue = NULL;
    switch (currentFunctionType) {
        case TYPE_BOOLEAN:
            retValue = createBooleanLiteral(false, line);
            break;
        case TYPE_POINTER: {
            Token *nilTok = newToken(TOKEN_NIL, "nil", line, 0);
            AST *nilNode = newASTNode(AST_NIL, nilTok);
            setTypeAST(nilNode, TYPE_POINTER);
            retValue = nilNode;
            break;
        }
        case TYPE_INT32:
        case TYPE_INT16:
        case TYPE_INT8:
        case TYPE_UINT64:
        case TYPE_UINT32:
        case TYPE_UINT16:
        case TYPE_UINT8:
        case TYPE_DOUBLE:
        case TYPE_LONG_DOUBLE:
        case TYPE_FLOAT:
        case TYPE_INT64:
            retValue = createNumberLiteral(0, currentFunctionType, line);
            break;
        default:
            retValue = NULL;
            break;
    }
    setLeft(ret, retValue);
    setTypeAST(ret, currentFunctionType);
    addChild(result, ret);

    free(node);
    return result;
}

static AST *desugarNode(AST *node, VarType currentFunctionType) {
    if (!node) return NULL;

    if (node->type == AST_FUNCTION_DECL) {
        VarType retType = node->var_type;
        if (node->left) {
            AST *newLeft = desugarNode(node->left, currentFunctionType);
            if (newLeft != node->left) setLeft(node, newLeft);
        }
        if (node->right) {
            AST *newRight = desugarNode(node->right, currentFunctionType);
            if (newRight != node->right) setRight(node, newRight);
        }
        if (node->extra) {
            AST *newBody = desugarNode(node->extra, retType);
            if (newBody != node->extra) setExtra(node, newBody);
        }
        for (int i = 0; i < node->child_count; i++) {
            if (!node->children || !node->children[i]) continue;
            AST *child = node->children[i];
            AST *newChild = desugarNode(child, currentFunctionType);
            if (newChild != child) {
                node->children[i] = newChild;
                if (newChild) newChild->parent = node;
            }
        }
        return node;
    }
    if (node->type == AST_PROCEDURE_DECL) {
        if (node->left) {
            AST *newLeft = desugarNode(node->left, currentFunctionType);
            if (newLeft != node->left) setLeft(node, newLeft);
        }
        if (node->extra) {
            AST *newExtra = desugarNode(node->extra, TYPE_VOID);
            if (newExtra != node->extra) setExtra(node, newExtra);
        }
        if (node->right) {
            AST *newRight = desugarNode(node->right, TYPE_VOID);
            if (newRight != node->right) setRight(node, newRight);
        }
        for (int i = 0; i < node->child_count; i++) {
            if (!node->children || !node->children[i]) continue;
            AST *child = node->children[i];
            AST *newChild = desugarNode(child, currentFunctionType);
            if (newChild != child) {
                node->children[i] = newChild;
                if (newChild) newChild->parent = node;
            }
        }
        return node;
    }

    if (node->left) {
        AST *newLeft = desugarNode(node->left, currentFunctionType);
        if (newLeft != node->left) setLeft(node, newLeft);
    }
    if (node->right) {
        AST *newRight = desugarNode(node->right, currentFunctionType);
        if (newRight != node->right) setRight(node, newRight);
    }
    if (node->extra) {
        AST *newExtra = desugarNode(node->extra, currentFunctionType);
        if (newExtra != node->extra) setExtra(node, newExtra);
    }
    for (int i = 0; i < node->child_count; i++) {
        if (!node->children || !node->children[i]) continue;
        AST *child = node->children[i];
        AST *newChild = desugarNode(child, currentFunctionType);
        if (newChild != child) {
            node->children[i] = newChild;
            if (newChild) newChild->parent = node;
        }
    }

    if (node->type == AST_MATCH) {
        return desugarMatchNode(node);
    }
    if (node->type == AST_TRY) {
        return desugarTryNode(node, currentFunctionType);
    }
    if (node->type == AST_THROW) {
        return desugarThrowNode(node, currentFunctionType);
    }
    return node;
}

static int declarationLine(AST *decl);

static bool astContainsExceptions(AST *node) {
    if (!node) return false;
    if (node->type == AST_TRY || node->type == AST_THROW) {
        return true;
    }
    if (astContainsExceptions(node->left)) return true;
    if (astContainsExceptions(node->right)) return true;
    if (astContainsExceptions(node->extra)) return true;
    for (int i = 0; i < node->child_count; i++) {
        if (astContainsExceptions(node->children[i])) return true;
    }
    return false;
}

static AST *findEnclosingCompound(AST *node);

static AST *findVarDeclAnywhere(AST *node, const char *ident, int referenceLine) {
    if (!node || !ident) return NULL;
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
    AST *res = findVarDeclAnywhere(node->left, ident, referenceLine);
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
    if (!node || node->type != AST_COMPOUND || node->i_val != 1) return false;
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
    if (!node) return;
    flattenDeclarationCompounds(node->left);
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
}

static AST *findDeclInCompound(AST *node, const char *ident, int referenceLine) {
    if (!node || !ident) return NULL;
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

static void ensureExceptionGlobals(AST *root) {
    if (!root || !astContainsExceptions(root)) {
        return;
    }
    AST *decls = getDeclsCompound(root);
    if (!decls) return;

    bool hasPending = false;
    bool hasValue = false;
    for (int i = 0; i < decls->child_count; i++) {
        AST *child = decls->children[i];
        if (!child || child->type != AST_VAR_DECL) continue;
        for (int j = 0; j < child->child_count; j++) {
            AST *varNode = child->children[j];
            if (!varNode || !varNode->token || !varNode->token->value) continue;
            if (strcasecmp(varNode->token->value, "__rea_exc_pending") == 0) {
                hasPending = true;
            } else if (strcasecmp(varNode->token->value, "__rea_exc_value") == 0) {
                hasValue = true;
            }
        }
    }

    if (!hasPending) {
        AST *pendingDecl = newASTNode(AST_VAR_DECL, NULL);
        Token *pendingTok = newToken(TOKEN_IDENTIFIER, "__rea_exc_pending", 0, 0);
        AST *pendingVar = newASTNode(AST_VARIABLE, pendingTok);
        setTypeAST(pendingVar, TYPE_BOOLEAN);
        AST *pendingType = cloneTypeForVar(TYPE_BOOLEAN, NULL, 0);
        addChild(pendingDecl, pendingVar);
        setRight(pendingDecl, pendingType);
        setTypeAST(pendingDecl, TYPE_BOOLEAN);
        setLeft(pendingDecl, createBooleanLiteral(false, 0));
        addChild(decls, pendingDecl);
    }

    if (!hasValue) {
        AST *valueDecl = newASTNode(AST_VAR_DECL, NULL);
        Token *valueTok = newToken(TOKEN_IDENTIFIER, "__rea_exc_value", 0, 0);
        AST *valueVar = newASTNode(AST_VARIABLE, valueTok);
        setTypeAST(valueVar, TYPE_INT64);
        AST *valueType = cloneTypeForVar(TYPE_INT64, NULL, 0);
        addChild(valueDecl, valueVar);
        setRight(valueDecl, valueType);
        setTypeAST(valueDecl, TYPE_INT64);
        setLeft(valueDecl, createNumberLiteral(0, TYPE_INT64, 0));
        addChild(decls, valueDecl);
    }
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

static void destroyClosureRegistry(void) {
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
    if (!node || !func) return false;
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

    if (node->left && functionCapturesOuterVisitor(node->left, func)) return true;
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
    if (!node) return;
    if (node->type == AST_FUNCTION_DECL || node->type == AST_PROCEDURE_DECL) {
        bool captures = functionCapturesOuter(node);
        recordClosureCapture(node, captures);
    }
    if (node->left) analyzeClosureCaptures(node->left);
    if (node->right) analyzeClosureCaptures(node->right);
    if (node->extra) analyzeClosureCaptures(node->extra);
    for (int i = 0; i < node->child_count; i++) {
        analyzeClosureCaptures(node->children[i]);
    }
}

static AST *findFunctionInSubtree(AST *node, const char *name) {
    if (!node || !name) return NULL;
    if ((node->type == AST_FUNCTION_DECL || node->type == AST_PROCEDURE_DECL) &&
        node->token && node->token->value &&
        strcasecmp(node->token->value, name) == 0) {
        return node;
    }
    AST *found = findFunctionInSubtree(node->left, name);
    if (found) return found;
    found = findFunctionInSubtree(node->right, name);
    if (found) return found;
    found = findFunctionInSubtree(node->extra, name);
    if (found) return found;
    for (int i = 0; i < node->child_count; i++) {
        found = findFunctionInSubtree(node->children[i], name);
        if (found) return found;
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

/* ------------------------------------------------------------------------- */
/*  Class and method collection                                             */
/* ------------------------------------------------------------------------- */

static void collectClasses(AST *node) {
    if (!node) return;
    if (node->type == AST_TYPE_DECL && node->left && node->left->type == AST_RECORD_TYPE && node->token && node->token->value) {
        ClassInfo *ci = (ClassInfo *)calloc(1, sizeof(ClassInfo));
        if (!ci) return;
        ci->name = strdup(node->token->value);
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
                fprintf(stderr, "Duplicate field '%s' in class '%s'\n", fname, ci->name);
                pascal_semantic_error_count++;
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
                    Value v = evaluateCompileTimeValue(field->left);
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
    if (node->left) collectClasses(node->left);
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
}

static void collectMethods(AST *node) {
    if (!node) return;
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
                    fprintf(stderr, "Method '%s' defined for unknown class '%s'\n", mname, cls);
                    pascal_semantic_error_count++;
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
                        fprintf(stderr, "Duplicate method '%s' in class '%s'\n", mname, cls);
                        pascal_semantic_error_count++;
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
        } else if (node->parent && node->parent->type == AST_COMPOUND) {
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
                                fprintf(stderr, "Duplicate method '%s' in class '%s'\n", fullname + strlen(cls) + 1, cls);
                                pascal_semantic_error_count++;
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
                            fprintf(stderr, "Duplicate method '%s' in class '%s'\n", fullname + strlen(cls) + 1, cls);
                            pascal_semantic_error_count++;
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
    if (node->left) collectMethods(node->left);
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
                if (!ci->parent) {
                    fprintf(stderr, "Unknown parent class '%s' for class '%s'\n", ci->parent_name, ci->name);
                    pascal_semantic_error_count++;
                }
            }
            s = s->next;
        }
    }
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
            if (ci && ci->parent) {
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
                            p = p->parent;
                        }
                        if (pm) {
                            AST *childDecl = (AST *)m->type_def;
                            AST *parentDecl = (AST *)pm->type_def;
                            if (!signaturesMatch(childDecl, parentDecl)) {
                                fprintf(stderr, "Method '%s' in class '%s' does not properly override parent method\n", m->name, ci->name);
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
static void reportUnknownField(int line, const char *field, const char *cls) {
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
        reportReaLineError(line, "Unknown field '%s' on class '%s'.", field ? field : "(null)", cls);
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
    /* Claim the class before recursing so a malformed cyclic `extends` chain
     * terminates here; linkParents() does not reject cycles. */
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

static const char *resolveExprClass(AST *expr, ClassInfo *currentClass) {
    if (!expr) return NULL;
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
        return resolveExprClass(expr->left, currentClass);
    case AST_FIELD_ACCESS: {
        const char *base = resolveExprClass(expr->left, currentClass);
        if (!base) return NULL;
        ClassInfo *ci = lookupClass(base);
        if (!ci) return NULL;
        const char *fname = expr->right && expr->right->token ? expr->right->token->value : NULL;
        Symbol *fs = lookupField(ci, fname);
        if (!fs) {
            reportUnknownField(expr && expr->token ? expr->token->line : 0, fname, base);
            pascal_semantic_error_count++;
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
    default:
        return NULL;
    }
}

static void validateNodeInternal(AST *node, ClassInfo *currentClass) {
    if (!node) return;

    ClassInfo *clsContext = currentClass;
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
        } else {
            clsContext = NULL;
        }
    }

    if (node->type == AST_ASSIGN) {
        AST *lhs = node->left;
        if (lhs && lhs->type == AST_VARIABLE && lhs->token && lhs->token->value) {
            const char *name = lhs->token->value;
            AST *decl = findStaticDeclarationInAST(name, lhs, gProgramRoot);
            if (decl && decl->type == AST_CONST_DECL) {
                reportConstWrite(lhs->token->line, name, NULL);
            }
        }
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
            /* The receiver's type is not known yet: under Aether a function may
             * read a global declared below it (`fn get() -> Int { ret one.v; }`
             * above `let one: R = ...;`), whose symbol this pass has not reached.
             * The field name is not a variable, so it was reported as
             * "identifier 'v' not in scope" (a model tester's battery,
             * 2026-12-02). Leave it to the compiler, which knows the global's
             * type; an unknown receiver gets its own error from the left child. */
            if (!clsName && frontendIsAether()) {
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
            if (!decl) {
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

        if (decl && decl->right) {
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
                    if (frontendIsAether() && firstExport->kind == REA_MODULE_EXPORT_CONST && node->parent &&
                        node->parent->type == AST_ASSIGN && node->parent->left == node) {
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

                        if (node->type_def) {
                            freeAST(node->type_def);
                            node->type_def = NULL;
                        }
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
                                if (node->type_def) {
                                    freeAST(node->type_def);
                                    node->type_def = NULL;
                                }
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
            if (enclosing && closureCapturesOuterScope(decl)) {
                bool partOfCall = false;
                AST *parent = node->parent;
                if (parent && parent->type == AST_PROCEDURE_CALL && parent->token && node->token &&
                    parent->token->value && node->token->value &&
                    strcasecmp(parent->token->value, node->token->value) == 0) {
                    partOfCall = true;
                }
                if (!partOfCall) {
                    reportReaLineError(node->token->line,
                                       "closure captures a local value that would escape its lifetime.");
                    pascal_semantic_error_count++;
                }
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
        const char *cls = resolveExprClass(node->left, clsContext);
        if (cls) {
            ClassInfo *ci = lookupClass(cls);
            const char *fname = node->right && node->right->token ? node->right->token->value : NULL;
            if (ci) {
                Symbol *fs = lookupField(ci, fname);
                if (!fs) {
                    reportUnknownField(node && node->token ? node->token->line : 0, fname, cls);
                    pascal_semantic_error_count++;
                } else if (fs->is_const && fs->value) {
                    /* Replace field access with constant literal */
                    Value *v = fs->value;
                    char buf[64];
                    Token *tok = NULL;
                    ASTNodeType newType = AST_NUMBER;
                    if (VALUE_TYPE(*v) == TYPE_DOUBLE || VALUE_TYPE(*v) == TYPE_REAL ||
                        VALUE_TYPE(*v) == TYPE_LONG_DOUBLE || VALUE_TYPE(*v) == TYPE_FLOAT) {
                        snprintf(buf, sizeof(buf), "%Lf", VAL_REAL_LD(*v));
                        tok = newToken(TOKEN_REAL_CONST, strdup(buf), 0, 0);
                        newType = AST_NUMBER;
                    } else if (VALUE_TYPE(*v) == TYPE_BOOLEAN) {
                        const char *lex = VAL_INT(*v) ? "true" : "false";
                        tok = newToken(VAL_INT(*v) ? TOKEN_TRUE : TOKEN_FALSE,
                                       strdup(lex), 0, 0);
                        newType = AST_BOOLEAN;
                    } else if (VALUE_TYPE(*v) == TYPE_STRING) {
                        // Two-level check: v->s_val (the StringObj wrapper)
                        // can itself be NULL, not just its buffer -- must
                        // not evaluate AS_STRING(*v) (dereferences s_val)
                        // before confirming the wrapper exists.
                        StringObj *v_str_obj = PSCAL_VALUE_PTR(*v, StringObj);
                        const char *str_content = (v_str_obj && v_str_obj->buffer) ? v_str_obj->buffer : NULL;
                        tok = newToken(TOKEN_STRING_CONST,
                                       str_content ? strdup(str_content) : strdup(""),
                                       0, 0);
                        newType = AST_STRING;
                    } else if (VALUE_TYPE(*v) == TYPE_CHAR) {
                        char chbuf[2] = {(char)AS_CHAR(*v), '\0'};
                        tok = newToken(TOKEN_STRING_CONST, strdup(chbuf), 0, 0);
                        newType = AST_STRING;
                    } else if (VALUE_TYPE(*v) == TYPE_ENUM && PSCAL_VALUE_PTR(*v, EnumObj) && PSCAL_VALUE_PTR(*v, EnumObj)->enum_name) {
                        tok = newToken(TOKEN_IDENTIFIER,
                                       strdup(PSCAL_VALUE_PTR(*v, EnumObj)->enum_name), 0, 0);
                        newType = AST_ENUM_VALUE;
                    } else if (isIntlikeType(VALUE_TYPE(*v))) {
                        snprintf(buf, sizeof(buf), "%lld", (long long)VAL_INT(*v));
                        tok = newToken(TOKEN_INTEGER_CONST, strdup(buf), 0, 0);
                        newType = AST_NUMBER;
                    }
                    if (tok) {
                        if (node->left) freeAST(node->left);
                        if (node->right) freeAST(node->right);
                        node->left = node->right = node->extra = NULL;
                        node->child_count = 0;
                        node->children = NULL;
                        node->token = tok;
                        node->type = newType;
                        setTypeAST(node, VALUE_TYPE(*v));
                        switch (VALUE_TYPE(*v)) {
                            case TYPE_STRING: {
                                StringObj *v_str_obj2 = PSCAL_VALUE_PTR(*v, StringObj);
                                node->i_val = (v_str_obj2 && v_str_obj2->buffer) ? (int)strlen(v_str_obj2->buffer) : 0;
                                break;
                            }
                            case TYPE_CHAR:
                                node->i_val = 1;
                                break;
                            case TYPE_BOOLEAN:
                                node->i_val = VAL_INT(*v) ? 1 : 0;
                                break;
                            case TYPE_ENUM: {
                                EnumObj *v_enum_obj = PSCAL_VALUE_PTR(*v, EnumObj);
                                node->i_val = v_enum_obj ? v_enum_obj->ordinal : 0;
                                break;
                            }
                            default:
                                break;
                        }
                    }
                } else if (fs->type_def) {
                    node->var_type = fs->type_def->var_type;
                    node->type_def = copyAST(fs->type_def);
                }
            }
        }
    } else if (node->type == AST_PROCEDURE_CALL) {
        if (handleModuleCall(node)) {
            if (moduleFromExpression(node->left)) {
                if (pushedGenericFrame) popGenericFrame();
                return;
            }
        }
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
                        AST *own = !exp && frontendIsAether() && binding->module->in_progress
                                       ? ownModuleFunction(binding->module, member) : NULL;
                        if (own) {
                            if (node->type_def) {
                                freeAST(node->type_def);
                                node->type_def = NULL;
                            }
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
                            if (node->type_def) {
                                freeAST(node->type_def);
                                node->type_def = NULL;
                            }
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
            if (!callDecl) {
                AST *scope = node->parent;
                while (scope && scope->type != AST_FUNCTION_DECL && scope->type != AST_PROCEDURE_DECL) {
                    scope = scope->parent;
                }
                if (scope) {
                    AST *body = (scope->type == AST_FUNCTION_DECL) ? scope->extra : scope->right;
                    callDecl = findFunctionInSubtree(body, node->token->value);
                }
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
                        fprintf(stderr,
                                "Legacy method call '%s' is no longer supported; use instance.%s() instead\n",
                                node->token->value, us + 1);
                        pascal_semantic_error_count++;
                    }
                }
            }
        }
        if (!callDecl && !node->left && node->token && node->token->value &&
            !qualifiedModuleCallResolved && node->i_val != 1) {
            char lowered[MAX_SYMBOL_LENGTH * 2];
            snprintf(lowered, sizeof(lowered), "%s", node->token->value);
            toLowerString(lowered);
            Symbol *proc_sym = lookupProcedure(lowered);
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
                    if (node->type_def) {
                        freeAST(node->type_def);
                        node->type_def = NULL;
                    }
                    if (firstExport->kind == REA_MODULE_EXPORT_FUNCTION && firstExport->decl) {
                        node->var_type = firstExport->decl->var_type;
                        node->type_def = firstExport->decl->right ? copyAST(firstExport->decl->right) : NULL;
                    } else {
                        node->var_type = TYPE_VOID;
                    }
                } else {
                    reportReaLineError(node->token->line,
                                       "'%s' is not callable.",
                                       node->token->value);
                    pascal_semantic_error_count++;
                }
            } else if (!isBuiltin(node->token->value) && proc_sym && proc_sym->is_defined) {
                reportReaNotInScope(node->token->line, node->token->value);
                pascal_semantic_error_count++;
            } else if (!isBuiltin(node->token->value) && (!proc_sym || !proc_sym->is_defined)) {
                reportReaNotInScope(node->token->line, node->token->value);
                pascal_semantic_error_count++;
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
                    if (!already && (ms || cls)) {
                        size_t ln = strlen(cls) + 1 + strlen(name) + 1;
                        char *m = (char*)malloc(ln);
                        if (m) {
                            snprintf(m, ln, "%s.%s", cls, name);
                            free(node->token->value);
                            node->token->value = m;
                            node->token->length = strlen(m);
                        }
                    }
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
        } else if (currentClass && node->token) {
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

            Symbol *procSym = lookupProcedure(lower);
            if (procSym && procSym->is_alias && procSym->real_symbol) {
                procSym = procSym->real_symbol;
            }

            if (procSym && procSym->type_def) {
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
                    if (frontendIsAether() && implicitCount == 1 && node->left && node->child_count > 0 &&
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
                        if (frontendIsAether() &&
                            (providedArgs < requiredArgs || providedArgs > explicitParams)) {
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
                        } else if (providedArgs < requiredArgs) {
                            reportReaLineError(node->token->line,
                                               "Not enough arguments for '%s'.",
                                               node->token->value);
                            pascal_semantic_error_count++;
                        } else if (providedArgs > explicitParams) {
                            reportReaLineError(node->token->line,
                                               "Too many arguments for '%s'.",
                                               node->token->value);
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
        for (int i = 0; i < node->child_count; i++) {
            if (node->children[i]) validateNodeInternal(node->children[i], clsContext);
        }
        if (node->extra && node->extra->type == AST_COMPOUND) {
            for (int i = 0; i < node->extra->child_count; i++) {
                AST *fieldAssign = node->extra->children[i];
                if (fieldAssign && fieldAssign->right) {
                    validateNodeInternal(fieldAssign->right, clsContext);
                }
            }
        }
        if (pushedGenericFrame) popGenericFrame();
        return;
    } else if (node->type == AST_ARRAY_ACCESS) {
        if (node->left) validateNodeInternal(node->left, clsContext);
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

    if (node->left) validateNodeInternal(node->left, recurseContext);
    if (node->right) validateNodeInternal(node->right, recurseContext);
    if (node->extra) validateNodeInternal(node->extra, recurseContext);
    for (int i = 0; i < node->child_count; i++) validateNodeInternal(node->children[i], recurseContext);

    if (pushedGenericFrame) popGenericFrame();
}

/* ------------------------------------------------------------------------- */
/*  Public entry                                                             */
/* ------------------------------------------------------------------------- */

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
    collectClasses(root);
    collectMethods(root);
    linkParents();
    assignVTableSlots();
    checkOverrides();
    addInheritedMethodAliases();
    analyzeClosureCaptures(root);
    validateNodeInternal(root, NULL);
    destroyClosureRegistry();
    refreshProcedureMethodCopies();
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
    gLastNotInScopeCount = 0;
    gLastUnknownFieldLine = -1;
    gLastUnknownFieldCount = 0;
    gLastUnknownFieldModule = NULL;
    gBareAssignCount = 0;
    ensureReaSymbolTables();
    ensureExceptionGlobals(root);
    AST *rewrittenRoot = desugarNode(root, TYPE_VOID);
    if (rewrittenRoot) {
        root = rewrittenRoot;
    }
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
    analyzeProgramWithBindings(root, &mainBindings);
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
    gActiveBindings = NULL;
    gProgramRoot = NULL;
}
