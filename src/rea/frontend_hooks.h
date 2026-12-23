#ifndef PSCAL_REA_FRONTEND_HOOKS_H
#define PSCAL_REA_FRONTEND_HOOKS_H

#include "ast/ast.h"

/*
 * Engine-owned interface for the behaviours the shared Rea/Aether frontend
 * engine needs from whichever front end is driving it.
 *
 * Two kinds of members:
 *   - Mandatory entry points (parse, semantic analysis, module access, ...):
 *     every front end provides these. The engine accessors fall back to the
 *     built-in Rea implementations when a front end installs no override, so
 *     the plain `rea` build needs no registration at all.
 *   - Optional behaviours (diagnostic codes, source rewriting, verbose-compat):
 *     default to no-ops / NULL when unset.
 *
 * Front ends install overrides via reaSetFrontendHooks(). This frees the engine
 * of any compile- or link-time dependency on a specific front end (no -D name
 * dispatch, no front-end headers), which is what lets it be lifted into its own
 * repo while Aether layers on top by registering hooks at startup.
 */
typedef struct ReaFrontendHooks {
    /* Mandatory entry points (NULL => engine uses its built-in Rea behaviour). */
    AST *(*parseSource)(const char *source);
    void (*setStrictMode)(int enable);
    void (*resetSymbolState)(void);
    void (*invalidateGlobalState)(void);
    void (*semanticSetSourcePath)(const char *path);
    void (*performSemanticAnalysis)(AST *root);
    int (*getLoadedModuleCount)(void);
    AST *(*getModuleAST)(int index);
    const char *(*getModulePath)(int index);
    const char *(*getModuleName)(int index);
    char *(*resolveImportPath)(const char *path);

    /* Optional behaviours (NULL => no-op / NULL result). */
    const char *(*inferDiagnosticCode)(const char *kind, const char *detail);
    char *(*rewriteSource)(const char *source, const char *path);
    void (*setVerboseCompatibilityDiagnostics)(int enable);
    int (*getVerboseCompatibilityDiagnostics)(void);
    /* A repair hint for an identifier the engine reports as not in scope
     * (e.g. a likely misspelling of a builtin), or NULL for none. "" means
     * the front end already reported this name: the engine prints nothing
     * but still counts the error. */
    const char *(*unknownIdentifierHint)(const char *ident);
    /* Set the file name the front end reports diagnostics under and return the
     * previous one. loadModuleRecursive() sets a module's path while it parses
     * that module, so a syntax error in it names the module's file, not the
     * file that imported it. */
    const char *(*swapReportPath)(const char *path);
    /* Why a `use` that was not found names another language's library
     * (`use "fmt"`), or NULL. The engine says so in its warning and leaves
     * that name off the "if 'x' comes from module ..." hints. */
    const char *(*foreignLibraryHint)(const char *path);
    /* A repair hint for a field the record does not declare, or NULL. */
    const char *(*unknownFieldHint)(const char *record, const char *field);
    /* The tokens of source as the front end's parser reads them, for --explore,
     * silently and in order; start is in source. NULL: the lexer's own. */
    void (*readTokens)(const char *source,
                       void (*each)(void *context, const char *start, size_t length, const char *kind),
                       void *context);
} ReaFrontendHooks;

/* Install the active front end's hooks. Passing NULL clears them. */
void reaSetFrontendHooks(const ReaFrontendHooks *hooks);

/* Engine-side accessors. Each is safe with no hooks installed: entry points run
 * the built-in Rea behaviour, optional behaviours no-op. */
AST *reaFrontendParseSource(const char *source);
bool reaFrontendReadTokens(const char *source,
                           void (*each)(void *context, const char *start, size_t length, const char *kind),
                           void *context); /* false: it has no reader of its own */
void reaFrontendSetStrictMode(int enable);
void reaFrontendResetSymbolState(void);
void reaFrontendInvalidateGlobalState(void);
void reaFrontendSemanticSetSourcePath(const char *path);
void reaFrontendPerformSemanticAnalysis(AST *root);
int reaFrontendGetLoadedModuleCount(void);
AST *reaFrontendGetModuleAST(int index);
const char *reaFrontendGetModulePath(int index);
const char *reaFrontendGetModuleName(int index);
char *reaFrontendResolveImportPath(const char *path);

const char *reaFrontendInferDiagnosticCode(const char *kind, const char *detail);
char *reaFrontendRewriteSource(const char *source, const char *path);
void reaFrontendSetVerboseCompatibilityDiagnostics(int enable);
int reaFrontendGetVerboseCompatibilityDiagnostics(void);
const char *reaFrontendUnknownIdentifierHint(const char *ident);
/* NULL, and no effect, when the front end has no report path. */
const char *reaFrontendSwapReportPath(const char *path);
/* NULL when the front end has no such hint. */
const char *reaFrontendForeignLibraryHint(const char *path);
const char *reaFrontendUnknownFieldHint(const char *record, const char *field);

/* Transient parse-time state (not a hook override): true for the duration of
 * a reaFrontendParseSource() call made on behalf of loadModuleRecursive()
 * (i.e. parsing a `use`d/imported dependency file), false while parsing the
 * program's own entry file. Front-end parsers (rea/src/rea/parser.c,
 * aether's ast_parser.c) read this to tell "my own top-level main()" apart
 * from "a dependency file's stray top-level main()" -- see the bare "main"
 * registration guard in each parser's function-registration tail. */
void reaFrontendSetParsingLibraryFile(int isLibraryFile);
int reaFrontendIsParsingLibraryFile(void);

#endif /* PSCAL_REA_FRONTEND_HOOKS_H */
