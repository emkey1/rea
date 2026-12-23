#include "rea/frontend_hooks.h"
#include "core/globals.h"

#include <stddef.h>

#include "rea/parser.h"
#include "rea/semantic.h"
#include "rea/state.h"

/* Zero-initialised => every hook NULL => engine uses its built-in defaults. */
static PSCAL_THREAD_LOCAL ReaFrontendHooks g_rea_frontend_hooks;

void reaSetFrontendHooks(const ReaFrontendHooks *hooks) {
    if (hooks) {
        g_rea_frontend_hooks = *hooks;
    } else {
        ReaFrontendHooks cleared = {0};
        g_rea_frontend_hooks = cleared;
    }
}

/* --- Mandatory entry points: default to the built-in Rea implementation. --- */

AST *reaFrontendParseSource(const char *source) {
    return g_rea_frontend_hooks.parseSource ? g_rea_frontend_hooks.parseSource(source)
                                            : parseRea(source);
}

bool reaFrontendReadTokens(const char *source,
                           void (*each)(void *context, const char *start, size_t length, const char *kind),
                           void *context) {
    if (!g_rea_frontend_hooks.readTokens) return false;
    g_rea_frontend_hooks.readTokens(source, each, context);
    return true;
}

void reaFrontendSetStrictMode(int enable) {
    if (g_rea_frontend_hooks.setStrictMode) g_rea_frontend_hooks.setStrictMode(enable);
    else reaSetStrictMode(enable);
}

void reaFrontendResetSymbolState(void) {
    if (g_rea_frontend_hooks.resetSymbolState) g_rea_frontend_hooks.resetSymbolState();
    else reaResetSymbolState();
}

void reaFrontendInvalidateGlobalState(void) {
    if (g_rea_frontend_hooks.invalidateGlobalState) g_rea_frontend_hooks.invalidateGlobalState();
    else reaInvalidateGlobalState();
}

void reaFrontendSemanticSetSourcePath(const char *path) {
    if (g_rea_frontend_hooks.semanticSetSourcePath) g_rea_frontend_hooks.semanticSetSourcePath(path);
    else reaSemanticSetSourcePath(path);
}

void reaFrontendPerformSemanticAnalysis(AST *root) {
    if (g_rea_frontend_hooks.performSemanticAnalysis) g_rea_frontend_hooks.performSemanticAnalysis(root);
    else reaPerformSemanticAnalysis(root);
}

int reaFrontendGetLoadedModuleCount(void) {
    return g_rea_frontend_hooks.getLoadedModuleCount ? g_rea_frontend_hooks.getLoadedModuleCount()
                                                     : reaGetLoadedModuleCount();
}

AST *reaFrontendGetModuleAST(int index) {
    return g_rea_frontend_hooks.getModuleAST ? g_rea_frontend_hooks.getModuleAST(index)
                                             : reaGetModuleAST(index);
}

const char *reaFrontendGetModulePath(int index) {
    return g_rea_frontend_hooks.getModulePath ? g_rea_frontend_hooks.getModulePath(index)
                                              : reaGetModulePath(index);
}

const char *reaFrontendGetModuleName(int index) {
    return g_rea_frontend_hooks.getModuleName ? g_rea_frontend_hooks.getModuleName(index)
                                              : reaGetModuleName(index);
}

char *reaFrontendResolveImportPath(const char *path) {
    return g_rea_frontend_hooks.resolveImportPath ? g_rea_frontend_hooks.resolveImportPath(path)
                                                  : reaResolveImportPath(path);
}

/* --- Optional behaviours: default to no-op / NULL. --- */

const char *reaFrontendInferDiagnosticCode(const char *kind, const char *detail) {
    if (g_rea_frontend_hooks.inferDiagnosticCode) {
        return g_rea_frontend_hooks.inferDiagnosticCode(kind, detail);
    }
    return NULL;
}

char *reaFrontendRewriteSource(const char *source, const char *path) {
    if (g_rea_frontend_hooks.rewriteSource) {
        return g_rea_frontend_hooks.rewriteSource(source, path);
    }
    return NULL;
}

void reaFrontendSetVerboseCompatibilityDiagnostics(int enable) {
    if (g_rea_frontend_hooks.setVerboseCompatibilityDiagnostics) {
        g_rea_frontend_hooks.setVerboseCompatibilityDiagnostics(enable);
    }
}

int reaFrontendGetVerboseCompatibilityDiagnostics(void) {
    if (g_rea_frontend_hooks.getVerboseCompatibilityDiagnostics) {
        return g_rea_frontend_hooks.getVerboseCompatibilityDiagnostics();
    }
    return 0;
}

const char *reaFrontendUnknownIdentifierHint(const char *ident) {
    if (g_rea_frontend_hooks.unknownIdentifierHint && ident) {
        return g_rea_frontend_hooks.unknownIdentifierHint(ident);
    }
    return NULL;
}

const char *reaFrontendSwapReportPath(const char *path) {
    return g_rea_frontend_hooks.swapReportPath ? g_rea_frontend_hooks.swapReportPath(path) : NULL;
}

const char *reaFrontendForeignLibraryHint(const char *path) {
    return g_rea_frontend_hooks.foreignLibraryHint && path ? g_rea_frontend_hooks.foreignLibraryHint(path)
                                                           : NULL;
}

const char *reaFrontendUnknownFieldHint(const char *record, const char *field) {
    return g_rea_frontend_hooks.unknownFieldHint && record && field
               ? g_rea_frontend_hooks.unknownFieldHint(record, field)
               : NULL;
}

static PSCAL_THREAD_LOCAL int g_rea_parsing_library_file = 0;

void reaFrontendSetParsingLibraryFile(int isLibraryFile) {
    g_rea_parsing_library_file = isLibraryFile ? 1 : 0;
}

int reaFrontendIsParsingLibraryFile(void) {
    return g_rea_parsing_library_file;
}
