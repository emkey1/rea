#include "common/stack_guard.h"
#include "rea/parser.h"
#include "ast/ast.h"
#include "core/types.h"
#include "symbol/symbol.h"
#include "core/utils.h"
#include "core/globals.h"
#include "core/token_arena.h"
#include "core/preproc.h"
#include "rea/frontend_hooks.h"
#include "rea/semantic.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdarg.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include "core/list.h"
#include "common/frontend_kind.h"

// Forward declaration from core/utils.c
// Provided by front-end stubs for Rea
void insertType(const char* name, AST* typeDef);

/* A constant or variable that the file declares above, while its class, module, function or block is open: what
 * its name means wherever the parser needs a value. (The compiler knows the program's constants by name in every
 * file, so a module could take the size of an array from the program that imported it.) */
typedef struct {
    char *name;
    bool isConstant;
    int scopes;  // how many were open where it stands
    Value value; // of a constant; TYPE_VOID if the parser doesn't know it
} ReaInnerName;

typedef struct {
    ReaLexer lexer;
    ReaToken current;
    ReaToken previous; // the token before `current`: what is missing is missing behind it
    int writeLine;     // of a write or writeln in the expression being read, which has no value; 0 if there is none
    VarType currentFunctionType;
    bool hadError;
    const char* currentClassName; // non-owning pointer to current class name while parsing class body
    const char* currentParentClassName; // non-owning pointer to current parent class name while in class body
    const char* currentModuleName; // non-owning pointer to current module name while inside module body
    int currentMethodIndex; // index of next method in current class for vtable
    int functionDepth; // nesting level of function/procedure declarations
    bool inModule;      // parsing module body
    bool markExport;    // export modifier seen for next declaration
    char **genericTypeNames;
    int genericTypeCount;
    int genericTypeCapacity;
    int *genericFrameStack;
    int genericFrameDepth;
    int genericFrameCapacity;
    ReaInnerName *innerNames; // the newest last
    int innerNameCount;
    int innerNameCapacity;
    int innerScopes; // how many classes, modules, functions and blocks are open
    int classNames;  // where the names of the class at hand begin
    int classScopes; // `innerScopes` directly inside it
    bool inStatic;   // in a static member of the class, which belongs to no object
    int tries;       // how many `try` blocks of this function are open here,
    int breakTries;  // how many were where the loop or switch begins that a `break` leaves,
    int loopTries;   // and the loop that a `continue` belongs to
    int forEachCount;
} ReaParser;

static void reaCheckToken(ReaParser *p);

static void reaAdvance(ReaParser *p) {
    p->previous = p->current;
    p->current = reaNextToken(&p->lexer);
    reaCheckToken(p);
}

static ReaToken reaPeekToken(ReaParser *p) {
    ReaLexer saved = p->lexer;
    return reaNextToken(&saved);
}

/* The token two ahead of p->current (i.e. one past what reaPeekToken returns). */
static ReaToken reaPeekToken2(ReaParser *p) {
    ReaLexer saved = p->lexer;
    reaNextToken(&saved);
    return reaNextToken(&saved);
}

/* Count of user-facing diagnostics written to stderr during the current parse.
 * Every parser diagnostic funnels through reaDiagf (all `reaDiagf( ...)`
 * sites in this file were mechanically routed to it), so a nonzero count means
 * the user already has something to react to. parseRea resets this to 0 before
 * its parse loop and, if it bails with p.hadError while this count is still 0,
 * emits a final backstop error anchored at the stalled token so a parse failure
 * is never silent (exit 1 with empty stderr was the worst case for both humans
 * and LLM repair loops -- nothing to react to). Mirrors aether's
 * g_aetherAstDiagCount backstop (ast_parser.c). */
static PSCAL_THREAD_LOCAL int g_reaParseDiagCount = 0;
static PSCAL_THREAD_LOCAL bool g_reaGaveUp = false;
static PSCAL_THREAD_LOCAL const char *g_reaModulePath = NULL;

const char *reaSwapModulePath(const char *path) {
    const char *before = g_reaModulePath;
    g_reaModulePath = path;
    return before;
}

/* stderr diagnostic sink: bumps the emitted-diagnostic counter so the
 * silent-failure backstop can tell whether the parse said anything, and names
 * the file in front of the line when that is not the program's own. */
static int reaDiagf(const char *fmt, ...) {
    if (g_reaGaveUp) return 0; /* the rest would be about what was not read */
    va_list ap;
    va_start(ap, fmt);
    if (g_reaModulePath && strncmp(fmt, "L%d: ", 5) == 0) {
        fprintf(stderr, "%s:%d: ", g_reaModulePath, va_arg(ap, int));
        fmt += 5;
    }
    int r = vfprintf(stderr, fmt, ap);
    va_end(ap);
    g_reaParseDiagCount++;
    return r;
}

/* An error that ends the parse: only the end of the file follows. */
static void reaGiveUp(ReaParser *p, int line, const char *why) {
    reaDiagf("L%d: %s.\n", line > 0 ? line : 1, why);
    g_reaGaveUp = true;
    p->hadError = true;
    p->current.type = REA_TOKEN_EOF;
    p->current.length = 0;
    reaInitLexer(&p->lexer, "");
}

/* A token in quotes, for a message. A long one is cut, between two characters. */
static void reaQuoteToken(const ReaToken *t, char *buf, size_t size) {
    size_t shown = t->length;
    if (shown > 40) {
        shown = 37;
        while (shown > 0 && ((unsigned char)t->start[shown] & 0xC0) == 0x80) shown--;
    }
    snprintf(buf, size, "'%.*s%s'", (int)shown, t->start, shown < t->length ? "..." : "");
}

/* A syntax error, `what` being what should have stood here. The first one ends the parse: what
 * follows it would be misread, and to go on without the missing part would make another program
 * of it. The line is that of the token before, behind which `what` is missing, or, with `here`,
 * that of the token which stands there instead. */
static void reaReportExpected(ReaParser *p, const char *what, bool here) {
    char found[80] = "the end of the file", why[320];
    int line = here && p->current.type != REA_TOKEN_EOF ? p->current.line : p->previous.line;
    if (p->current.type != REA_TOKEN_EOF) {
        reaQuoteToken(&p->current, found, sizeof(found));
        if (p->current.line != line) {
            size_t used = strlen(found);
            snprintf(found + used, sizeof(found) - used, " on line %d", p->current.line);
        }
    }
    snprintf(why, sizeof(why), "expected %s, found %s", what, found);
    reaGiveUp(p, line, why);
}

static void reaExpected(ReaParser *p, const char *what) { reaReportExpected(p, what, false); }

/* The next token must be this one, and is read; false if it is another, which ends the parse. */
static bool reaExpect(ReaParser *p, ReaTokenType type, const char *what) {
    if (p->current.type != type) {
        reaExpected(p, what);
        return false;
    }
    reaAdvance(p);
    return true;
}

/* The '}' of the block, class or switch that begins on line `from`. */
static bool reaExpectClosingBrace(ReaParser *p, const char *of, int from) {
    char what[96];
    snprintf(what, sizeof(what), "'}' at the end of the %s that begins on line %d", of, from);
    return reaExpect(p, REA_TOKEN_RIGHT_BRACE, what);
}

/* What the lexer passes on as it finds it, for Aether has its own rules for these: a text without
 * its closing quote, a comment without its end, `0x` alone or `12ab`, `#define`, and characters
 * that mean nothing. Binary numbers (`0b101`) come as two tokens and are put together here. */
static void reaCheckToken(ReaParser *p) {
    ReaToken *t = &p->current;
    char quoted[80], why[200];
    switch (t->type) {
        case REA_TOKEN_EOF:
            if (p->lexer.openCommentLine > 0) {
                reaGiveUp(p, p->lexer.openCommentLine, "the comment that begins here has no end: '*/' is missing");
            }
            return;
        case REA_TOKEN_STRING: {
            size_t at = 1;
            while (at + 1 < t->length) at += t->start[at] == '\\' ? 2 : 1;
            if (at + 1 == t->length && t->start[at] == t->start[0]) return;
            reaQuoteToken(t, quoted, sizeof(quoted));
            snprintf(why, sizeof(why), "the text %s has no closing quote on its line", quoted);
            break;
        }
        case REA_TOKEN_NUMBER: {
            const char *end = t->start + t->length;
            if (t->length == 1 && t->start[0] == '0' && (*end == 'b' || *end == 'B')) {
                size_t digits = 1;
                while (end[digits] == '0' || end[digits] == '1' ||
                       (digits > 1 && end[digits] == '_' && (end[digits + 1] == '0' || end[digits + 1] == '1'))) {
                    digits++;
                }
                if (digits > 1) {
                    p->lexer.pos += digits;
                    t->length += digits;
                    end += digits;
                }
            }
            bool noDigits = t->length == 2 && (t->start[1] == 'x' || t->start[1] == 'X');
            if (!noDigits && !isalnum((unsigned char)*end) && *end != '_') return;
            while (isalnum((unsigned char)*end) || *end == '_') end++;
            t->length = (size_t)(end - t->start);
            reaQuoteToken(t, quoted, sizeof(quoted));
            snprintf(why, sizeof(why), "%s is not a number", quoted);
            break;
        }
        case REA_TOKEN_IMPORT: {
            if (t->start[0] != '#' || (t->length == 7 && strncmp(t->start, "#import", 7) == 0)) return;
            static const char *const conditionals[] = {"#ifdef", "#ifndef", "#elseif", "#elif", "#else", "#endif"};
            const char *what = "is not known: Rea has '#import' and '#ifdef'";
            for (size_t i = 0; i < sizeof(conditionals) / sizeof(conditionals[0]); i++) {
                if (strlen(conditionals[i]) == t->length && strncmp(t->start, conditionals[i], t->length) == 0) {
                    what = "must be the first word on its line";
                }
            }
            reaQuoteToken(t, quoted, sizeof(quoted));
            snprintf(why, sizeof(why), "%s %s", quoted, what);
            break;
        }
        case REA_TOKEN_UNKNOWN: {
            uint32_t codepoint = 0;
            size_t bytes = 1;
            if ((unsigned char)t->start[0] < 0x80) {
                codepoint = (unsigned char)t->start[0];
            } else if (!decodeUtf8Codepoint(t->start, strnlen(t->start, 4), &codepoint, &bytes)) {
                reaGiveUp(p, t->line, "this is not UTF-8 text");
                return;
            }
            if (codepoint > 0x20 && codepoint < 0x7F) {
                snprintf(why, sizeof(why), "the character '%c' has no meaning in Rea", (char)codepoint);
            } else if (codepoint <= 0x20 || (codepoint >= 0x7F && codepoint <= 0xA0) || codepoint == 0xFEFF) {
                snprintf(why, sizeof(why), "the character U+%04X has no meaning in Rea", (unsigned)codepoint);
            } else {
                snprintf(why, sizeof(why), "the character '%.*s' (U+%04X) has no meaning in Rea", (int)bytes, t->start,
                         (unsigned)codepoint);
            }
            break;
        }
        default:
            return;
    }
    reaGiveUp(p, t->line, why);
}

/* Asked by the functions that a program's nesting goes through. */
static bool reaNestedTooDeeply(ReaParser *p) {
    if (!pscalStackLow()) return false;
    reaGiveUp(p, p->current.line, PSCAL_NESTED_TOO_DEEPLY);
    return true;
}

/* 'x' is a char, wide if it takes several bytes, and "x" a str of one character. */
static VarType reaLiteralType(const char *text, size_t len, bool single_quotes) {
    const bool unicode = isValidUtf8Bytes(text, len) && utf8CodepointCount(text, len) < len;
    if (single_quotes && len == 1) return TYPE_CHAR;
    if (single_quotes && unicode && utf8CodepointCount(text, len) == 1) return TYPE_WIDECHAR;
    return unicode ? TYPE_UNICODE_STRING : TYPE_STRING;
}

static bool tokenIsTypeKeyword(ReaTokenType t);
static Token *copyCurrentTokenAsIdentifier(ReaParser *p);

// Strict mode control
static PSCAL_THREAD_LOCAL int g_rea_strict_mode = 0;
void reaSetStrictMode(int enable) { g_rea_strict_mode = enable ? 1 : 0; }

// Strict scan for forbidden top-level constructs
static bool strictScanTop(AST* n) {
    if (!n || astNoRoomFor(n)) return false;
    if ((n->type == AST_VARIABLE && n->token && n->token->value &&
         (strcasecmp(n->token->value, "myself") == 0 ||
          strcasecmp(n->token->value, "my") == 0)) ||
        n->type == AST_RETURN) {
        return true;
    }
    if (strictScanTop(astOwnLeft(n))) return true;
    if (strictScanTop(n->right)) return true;
    if (strictScanTop(n->extra)) return true;
    for (int i = 0; i < n->child_count; i++) {
        if (strictScanTop(n->children[i])) return true;
    }
    return false;
}

/* True when `sym` is an alias published on behalf of a class's constructor -- the
 * `Class.Class` method shape, which is exactly what restoreConstructorAliasesImpl()
 * (pscal-core core/cache.c) and this file's own constructor-alias block below both
 * key on, read backwards. `registeredName` is the (lowered) name being registered;
 * an undotted one is a free function, never a constructor, and must not adopt the
 * constructor's symbol. */
static bool reaAliasTargetIsConstructor(const Symbol *sym, const char *registeredName) {
    if (!sym || !sym->is_alias || !sym->real_symbol) return false;
    if (!registeredName || strchr(registeredName, '.') != NULL) return false;

    const Symbol *target = sym->real_symbol;
    if (!target->name) return false;

    const char *last_dot = strrchr(target->name, '.');
    if (!last_dot || last_dot == target->name) return false;  /* undotted => not a method */
    const char *method_name = last_dot + 1;
    if (*method_name == '\0') return false;

    size_t prefix_len = (size_t)(last_dot - target->name);
    char class_buf[MAX_SYMBOL_LENGTH];
    if (prefix_len == 0 || prefix_len >= sizeof(class_buf)) return false;
    memcpy(class_buf, target->name, prefix_len);
    class_buf[prefix_len] = '\0';

    /* Compare simple names so a module-qualified constructor still matches. */
    const char *class_simple = strrchr(class_buf, '.');
    class_simple = class_simple ? class_simple + 1 : class_buf;
    if (!*class_simple) return false;

    return strcasecmp(method_name, class_simple) == 0;
}

/* True when a real routine, not an alias, already answers to `name` in `table`.
 *
 * The other side of reaAliasTargetIsConstructor: that one keeps a free function
 * declared after its same-named class from adopting the constructor's symbol, and
 * this one keeps a class declared after its same-named free function from burying
 * the function under the constructor's bare-name aliases. hashTableInsert prepends,
 * so an alias published later wins every lookup of the bare name: `gadget(3)`
 * bound to the constructor, and the compiler only got it right by accident, adding
 * a second `gadget` symbol on top when it compiled the function body. That left
 * two non-alias `gadget` entries for the bytecode cache to write, and on a cached
 * run the loader reached the constructor through the alias and gave it the stray
 * entry's address 0, so `new Gadget(7)` re-ran the program's global
 * initialisation forever. An alias yields to the routine instead, as
 * ensureConstructorAliasForClass (semantic.c) and pscal-core's
 * ensureProcedureAlias already do; `new` finds the constructor by its dotted
 * `Class.Class` name (resolveConstructorCallName, pscal-core compiler.c). */
static bool reaNameHeldByRoutine(HashTable *table, const char *name) {
    Symbol *existing = (table && name) ? hashTableLookup(table, name) : NULL;
    return existing && !existing->is_alias;
}

static HashTable *reaEnsureProcedureTable(void) {
    if (!procedure_table) {
        procedure_table = createHashTable();
    }
    if (!current_procedure_table) {
        current_procedure_table = procedure_table;
    }
    return current_procedure_table ? current_procedure_table : procedure_table;
}

static void ensureGenericFrameCapacity(ReaParser *p) {
    if (p->genericFrameDepth >= p->genericFrameCapacity) {
        int newCap = p->genericFrameCapacity ? p->genericFrameCapacity * 2 : 8;
        int *resized = (int *)realloc(p->genericFrameStack, (size_t)newCap * sizeof(int));
        if (!resized) {
            reaDiagf( "Memory allocation failure expanding generic frame stack.\n");
            EXIT_FAILURE_HANDLER();
        }
        p->genericFrameStack = resized;
        p->genericFrameCapacity = newCap;
    }
}

static bool typeNameAlreadyDefined(const char *name) {
    if (!name) return false;
    for (TypeEntry *entry = type_table; entry; entry = entry->next) {
        if (entry->name && strcasecmp(entry->name, name) == 0) {
            return true;
        }
    }
    return false;
}

static void ensureGenericNameCapacity(ReaParser *p) {
    if (p->genericTypeCount >= p->genericTypeCapacity) {
        int newCap = p->genericTypeCapacity ? p->genericTypeCapacity * 2 : 16;
        char **resized = (char **)realloc(p->genericTypeNames, (size_t)newCap * sizeof(char *));
        if (!resized) {
            reaDiagf( "Memory allocation failure expanding generic parameter table.\n");
            EXIT_FAILURE_HANDLER();
        }
        for (int i = p->genericTypeCapacity; i < newCap; i++) {
            resized[i] = NULL;
        }
        p->genericTypeNames = resized;
        p->genericTypeCapacity = newCap;
    }
}

static void pushGenericFrame(ReaParser *p) {
    ensureGenericFrameCapacity(p);
    p->genericFrameStack[p->genericFrameDepth++] = p->genericTypeCount;
}

static void popGenericFrame(ReaParser *p) {
    if (p->genericFrameDepth <= 0) return;
    int frameStart = p->genericFrameStack[--p->genericFrameDepth];
    for (int i = p->genericTypeCount - 1; i >= frameStart; i--) {
        free(p->genericTypeNames[i]);
        p->genericTypeNames[i] = NULL;
    }
    p->genericTypeCount = frameStart;
}

static bool addGenericParam(ReaParser *p, const char *name, int line) {
    if (p->genericFrameDepth <= 0) return false;
    int frameStart = p->genericFrameStack[p->genericFrameDepth - 1];
    for (int i = frameStart; i < p->genericTypeCount; i++) {
        if (p->genericTypeNames[i] && strcasecmp(p->genericTypeNames[i], name) == 0) {
            reaDiagf( "L%d: duplicate generic parameter '%s'.\n", line, name);
            p->hadError = true;
            return false;
        }
    }
    ensureGenericNameCapacity(p);
    p->genericTypeNames[p->genericTypeCount] = strdup(name);
    if (!p->genericTypeNames[p->genericTypeCount]) {
        reaDiagf( "Memory allocation failure storing generic parameter name.\n");
        EXIT_FAILURE_HANDLER();
    }
    p->genericTypeCount++;
    return true;
}

static bool isGenericTypeParam(const ReaParser *p, const char *name) {
    if (!name) return false;
    for (int i = p->genericTypeCount - 1; i >= 0; i--) {
        if (p->genericTypeNames[i] && strcasecmp(p->genericTypeNames[i], name) == 0) {
            return true;
        }
    }
    return false;
}

static void clearGenericState(ReaParser *p) {
    if (!p) return;
    for (int i = 0; i < p->genericTypeCount; i++) {
        free(p->genericTypeNames[i]);
    }
    free(p->genericTypeNames);
    p->genericTypeNames = NULL;
    p->genericTypeCount = 0;
    p->genericTypeCapacity = 0;
    free(p->genericFrameStack);
    p->genericFrameStack = NULL;
    p->genericFrameDepth = 0;
    p->genericFrameCapacity = 0;
}

/* --------------------------------------------------------------------- */
/*  Helpers for array handling                                           */
/* --------------------------------------------------------------------- */

// Forward declarations from the compiler and core utilities.  These are
// needed so the parser can evaluate constant expressions for array bounds
// without pulling in heavy headers.
Value evaluateCompileTimeValue(AST *node); // from compiler/compiler.c
void freeValue(Value *v);                  // from core/utils.c
void addCompilerConstant(const char* name, const Value* value, int line); // from compiler/compiler.h
Value evaluateConstantDeclaration(AST* expr, VarType type);               // the same
bool becomeLiteral(AST* node, const Value* value);                        // the same
static AST *parseExpression(ReaParser *p); // forward for array helpers
static AST *parseStringLiteralSequence(ReaParser *p);
static AST *parseWriteArgument(ReaParser *p); // forward

// Debug tracing for parser steps (enabled with REA_DEBUG_PARSE=1)
/* parser debug tracing removed */

// Parse a sequence of bracketed index expressions after an expression and
// build an AST_ARRAY_ACCESS node.  For multi-dimensional access like
// `a[1][2]` this gathers both indices into a single AST node.
static AST *parseArrayAccess(ReaParser *p, AST *base) {
    AST *access = newASTNode(AST_ARRAY_ACCESS, NULL);
    setLeft(access, base);
    /*
     * Array accesses cannot be typed without semantic information.
     * Mark the access node's type as unknown so later stages can
     * refine it based on the array's declared element type.
     */
    setTypeAST(access, TYPE_UNKNOWN);
    while (p->current.type == REA_TOKEN_LEFT_BRACKET) {
        reaAdvance(p); // consume '['
        AST *indexExpr = parseExpression(p);
        if (!indexExpr) break;
        addChild(access, indexExpr);
        reaExpect(p, REA_TOKEN_RIGHT_BRACKET, "']' after the index");
    }
    return access;
}

static int reaOpenNames(ReaParser *p) {
    p->innerScopes++;
    return p->innerNameCount;
}

static void reaCloseNames(ReaParser *p, int from) {
    p->innerScopes--;
    while (p->innerNameCount > from) {
        ReaInnerName *last = &p->innerNames[--p->innerNameCount];
        free(last->name);
        freeValue(&last->value);
    }
}

/* `value` is that of a constant, if it is known. */
static void reaNoteName(ReaParser *p, const char *name, bool isConstant, const Value *value) {
    if (!name) return;
    if (p->innerNameCount == p->innerNameCapacity) {
        int capacity = p->innerNameCapacity ? p->innerNameCapacity * 2 : 32;
        ReaInnerName *names = (ReaInnerName *)realloc(p->innerNames, (size_t)capacity * sizeof(ReaInnerName));
        if (!names) {
            fprintf(stderr, "Memory allocation failure noting the names of a block.\n");
            EXIT_FAILURE_HANDLER();
        }
        p->innerNames = names;
        p->innerNameCapacity = capacity;
    }
    p->innerNames[p->innerNameCount++] =
        (ReaInnerName){strdup(name), isConstant, p->innerScopes, value ? makeCopyOfValue(value) : makeVoid()};
}

/* The constant `name` of the class `cls` or of one above it. Their values are literals: see parseConstDecl(). */
static AST *reaClassConstant(const char *cls, const char *name) {
    for (int up = 0; cls && up <= PSCAL_MAX_RECORD_EMBED_DEPTH; up++) {
        AST *type = lookupType(cls);
        if (!type || type->type != AST_RECORD_TYPE) {
            if (type && !type->token && type->type == AST_VARIABLE) freeAST(type); // see parseVarDecl()
            return NULL;
        }
        for (int i = 0; i < type->child_count; i++) {
            AST *member = type->children[i];
            if (member && member->type == AST_CONST_DECL && member->token && member->token->value &&
                strcasecmp(member->token->value, name) == 0) return member;
        }
        cls = type->extra && type->extra->token ? type->extra->token->value : NULL;
    }
    return NULL;
}

typedef enum { REA_NAME_UNKNOWN, REA_NAME_VARIABLE, REA_NAME_CONSTANT } ReaNameKind;

static ReaNameKind reaKindOf(const ReaInnerName *name, Value *value) {
    *value = makeCopyOfValue(&name->value);
    return name->isConstant ? REA_NAME_CONSTANT : REA_NAME_VARIABLE;
}

/* What `name` means where the parser stands: the names of the function and its blocks come first, then the
 * constants of the class, those of the classes above it, and what is outside. The caller frees `value`, which
 * is TYPE_VOID for anything but a constant whose value is known. */
static ReaNameKind reaMeaning(ReaParser *p, const char *name, Value *value) {
    int outside = p->currentClassName ? p->classNames : 0;
    *value = makeVoid();
    for (int i = p->innerNameCount - 1; i >= outside; i--) {
        if (strcasecmp(p->innerNames[i].name, name) == 0) return reaKindOf(&p->innerNames[i], value);
    }
    AST *inherited = p->currentClassName ? reaClassConstant(p->currentParentClassName, name) : NULL;
    if (inherited) {
        *value = evaluateCompileTimeValue(inherited->left);
        return REA_NAME_CONSTANT;
    }
    for (int i = outside - 1; i >= 0; i--) {
        if (strcasecmp(p->innerNames[i].name, name) == 0) return reaKindOf(&p->innerNames[i], value);
    }
    return REA_NAME_UNKNOWN;
}

/* The constant `name` of the class `cls` as `Grid.SIZE` reads it. False if there is none; if its value isn't
 * known, that is TYPE_VOID. The caller frees `value`. */
static bool reaMemberConstant(ReaParser *p, const char *cls, const char *name, Value *value) {
    *value = makeVoid();
    if (p->currentClassName && strcasecmp(cls, p->currentClassName) == 0) {
        for (int i = p->classNames; i < p->innerNameCount; i++) {
            if (p->innerNames[i].scopes == p->classScopes && strcasecmp(p->innerNames[i].name, name) == 0) {
                *value = makeCopyOfValue(&p->innerNames[i].value);
                return true;
            }
        }
        cls = p->currentParentClassName; // the type table has only what stood in the class when it began
    }
    AST *constant = reaClassConstant(cls, name);
    if (constant) *value = evaluateCompileTimeValue(constant->left);
    return constant != NULL;
}

/* Puts the values of constants into `expr` in place of their names. False if a name in it has no value here:
 * `*kind` says what it is, and `*name` is its token. */
static bool reaFillInConstants(ReaParser *p, AST *expr, ReaNameKind *kind, const Token **name) {
    if (!expr || astNoRoomFor(expr)) return true;
    Value value = makeVoid();
    if (expr->type == AST_VARIABLE && expr->token && expr->token->value) {
        *kind = reaMeaning(p, expr->token->value, &value);
        bool known = becomeLiteral(expr, &value);
        freeValue(&value);
        if (!known) *name = expr->token;
        return known;
    }
    if (expr->type == AST_FIELD_ACCESS) {
        // `Grid.SIZE`
        const Token *of = expr->left && expr->left->type == AST_VARIABLE ? expr->left->token : NULL;
        const Token *member = expr->right ? expr->right->token : NULL;
        *kind = REA_NAME_UNKNOWN;
        *name = member;
        if (!of || !of->value || !member || !member->value) return false;
        ReaNameKind left = reaMeaning(p, of->value, &value);
        freeValue(&value);
        if (left == REA_NAME_UNKNOWN) {
            // `Color.RED`
            char listed[MAX_SYMBOL_LENGTH * 2 + 2];
            snprintf(listed, sizeof(listed), "%s$%s", of->value, member->value);
            bool found = reaMeaning(p, listed, &value) == REA_NAME_CONSTANT && becomeLiteral(expr, &value);
            freeValue(&value);
            if (found) return true;
        }
        bool known = left == REA_NAME_UNKNOWN && reaMemberConstant(p, of->value, member->value, &value) &&
                     becomeLiteral(expr, &value);
        freeValue(&value);
        return known;
    }
    if (!reaFillInConstants(p, astOwnLeft(expr), kind, name) || !reaFillInConstants(p, expr->right, kind, name) ||
        !reaFillInConstants(p, expr->extra, kind, name)) return false;
    for (int i = 0; i < expr->child_count; i++) {
        if (!reaFillInConstants(p, expr->children[i], kind, name)) return false;
    }
    return true;
}

// Parse array type suffixes after a variable name in a declaration, e.g.
// `int a[10];`  Returns a new AST_ARRAY_TYPE node wrapping the provided
// base type.  The resulting node's children are AST_SUBRANGE bounds with
// 0-based indexing, and *vtype_out is set to TYPE_ARRAY.
static AST *parseArrayType(ReaParser *p, AST *baseType, VarType *vtype_out, bool allowOpen) {
    AST *arrType = newASTNode(AST_ARRAY_TYPE, NULL);
    setTypeAST(arrType, TYPE_ARRAY);
    setRight(arrType, baseType);
    while (p->current.type == REA_TOKEN_LEFT_BRACKET) {
        int line = p->current.line;
        reaAdvance(p); // consume '['
        bool openDimension = false;
        AST *dimExpr = NULL;
        if (p->current.type == REA_TOKEN_RIGHT_BRACKET) {
            openDimension = true;
        } else {
            dimExpr = parseExpression(p);
        }
        if (!reaExpect(p, REA_TOKEN_RIGHT_BRACKET, "']' after the size of the array")) break;

        if (openDimension) {
            if (!allowOpen) {
                reaDiagf( "L%d: Missing array size.\n", line);
                p->hadError = true;
            }
            continue;
        }

        // Evaluate dimension to a constant upper bound
        int high = -1;
        ReaNameKind kind = REA_NAME_UNKNOWN;
        const Token *name = NULL;
        if (dimExpr && !reaFillInConstants(p, dimExpr, &kind, &name)) {
            const char *text = name && name->value ? name->value : "";
            if (kind == REA_NAME_VARIABLE) {
                reaDiagf("L%d: the size of an array must be a constant, and '%s' is a variable.\n", line, text);
            } else {
                reaDiagf("L%d: the size of an array must be a number or a constant that this file declares above, "
                         "and '%s' is neither.\n", line, text);
            }
            p->hadError = true;
            freeAST(dimExpr);
        } else if (dimExpr) {
            Value v = evaluateCompileTimeValue(dimExpr);
            if (astTooDeepLine(NULL)) reaGiveUp(p, line, PSCAL_NESTED_TOO_DEEPLY);
            VarType vt = VALUE_TYPE(v);
            if (vt == TYPE_INT64 || vt == TYPE_INT32 || vt == TYPE_INT16 || vt == TYPE_INT8 || vt == TYPE_UINT64 || vt == TYPE_UINT32 || vt == TYPE_UINT16 || vt == TYPE_UINT8 || vt == TYPE_WORD || vt == TYPE_BYTE || vt == TYPE_INTEGER) {
                long long size = VAL_INT(v);
                if (size <= 0 || size > INT_MAX) {
                    reaDiagf( "L%d: an array cannot have %lld elements.\n", line, size);
                    p->hadError = true;
                } else {
                    high = (int)size - 1;
                }
            } else {
                reaDiagf( "L%d: Array size must be a constant integer.\n", line);
                p->hadError = true;
            }
            freeValue(&v);
            freeAST(dimExpr);
        }

        Token *lowTok = newToken(TOKEN_INTEGER_CONST, "0", line, 0);
        AST *lowNode = newASTNode(AST_NUMBER, lowTok);
        setTypeAST(lowNode, TYPE_INT64);
        lowNode->i_val = 0;
        char buf[32];
        snprintf(buf, sizeof(buf), "%d", high);
        Token *highTok = newToken(TOKEN_INTEGER_CONST, buf, line, 0);
        AST *highNode = newASTNode(AST_NUMBER, highTok);
        setTypeAST(highNode, TYPE_INT64);
        highNode->i_val = high;
        AST *range = newASTNode(AST_SUBRANGE, NULL);
        setLeft(range, lowNode);
        setRight(range, highNode);
        setTypeAST(range, TYPE_INT64);
        addChild(arrType, range);
    }
    if (vtype_out) *vtype_out = TYPE_ARRAY;
    return arrType;
}

static AST *parseAssignment(ReaParser *p);
static AST *parseConditional(ReaParser *p);
static AST *parseEquality(ReaParser *p);
static AST *parseComparison(ReaParser *p);
static AST *parseShift(ReaParser *p);
static AST *parseAdditive(ReaParser *p);
static AST *parseTerm(ReaParser *p);
static AST *parseFactor(ReaParser *p);
static AST *parseBitwiseAnd(ReaParser *p);
static AST *parseBitwiseXor(ReaParser *p);
static AST *parseBitwiseOr(ReaParser *p);
static AST *parseLogicalAnd(ReaParser *p);
static AST *parseLogicalOr(ReaParser *p);
static AST *parseStatement(ReaParser *p);
static AST *parseVarDecl(ReaParser *p);
static AST *parseReturn(ReaParser *p);
static AST *parseBreak(ReaParser *p);
static AST *parseJoin(ReaParser *p);
static AST *parseIf(ReaParser *p);
static AST *parseWhile(ReaParser *p);
static AST *parseBlock(ReaParser *p);
static AST *parseImport(ReaParser *p);
static AST *parseModule(ReaParser *p);
static void markExported(AST *node);
static AST *parseFunctionDecl(ReaParser *p, Token *nameTok, AST *typeNode, VarType vtype, int methodIndex, bool pointerWrapped);
static int reaNextMethodIndex(ReaParser *p);
static AST *parseDoWhile(ReaParser *p);
static AST *parseFor(ReaParser *p);
static AST *parseSwitch(ReaParser *p);
static AST *parseConstDecl(ReaParser *p);
static AST *parseTypeAlias(ReaParser *p);
static AST *parsePointerParamType(ReaParser *p);
static AST *parseFunctionPointerParamTypes(ReaParser *p);
static AST *buildProcPointerType(AST *returnType, AST *paramList);
static AST *parsePointerVariableAfterName(ReaParser *p, Token *nameTok, AST *baseType);
static AST *parseCallTypeArgumentList(ReaParser *p);
static bool looksLikeCallTypeArguments(ReaParser *p);
static AST *parseMatch(ReaParser *p);
static AST *parseTry(ReaParser *p);
static AST *parseThrow(ReaParser *p);
static AST *parseForEach(ReaParser *p);
static bool reaAtForEach(ReaParser *p);
static AST *reaCall(const char *name, int line);
static AST *reaDeclare(const char *name, AST *type, AST *value, int line);
static void reaNameStatic(Token *name, const char *cls);
static AST *ensureCompound(AST *node);
static AST *parseArrayType(ReaParser *p, AST *baseType, VarType *vtype_out, bool allowOpen);
static bool tokenIsIdentifierLike(ReaTokenType t);
static bool tokenIsNameToken(ReaTokenType t);
static bool reaStartsExpression(ReaTokenType t);

// Access to global type table provided by Pascal front end
AST *lookupType(const char* name);

static AST *parseGenericParameterList(ReaParser *p) {
    AST *list = newASTNode(AST_COMPOUND, NULL);
    while (p->current.type != REA_TOKEN_GREATER || list->child_count > 0) {
        if (!tokenIsIdentifierLike(p->current.type)) {
            reaExpected(p, "the name of a type parameter");
            freeAST(list);
            return NULL;
        }
        Token *paramTok = copyCurrentTokenAsIdentifier(p);
        if (!paramTok) {
            reaDiagf( "Memory allocation failure while parsing generic parameter.\n");
            EXIT_FAILURE_HANDLER();
        }
        if (!addGenericParam(p, paramTok->value, paramTok->line)) {
            // keep parsing to surface additional errors but avoid duplicating nodes
        }
        AST *paramNode = newASTNode(AST_VARIABLE, paramTok);
        addChild(list, paramNode);
        reaAdvance(p);
        if (p->current.type != REA_TOKEN_COMMA) break;
        reaAdvance(p);
    }
    if (!reaExpect(p, REA_TOKEN_GREATER, "',' or '>' after a type parameter")) {
        freeAST(list);
        return NULL;
    }
    return list;
}

// Helper to rewrite 'continue' statements to 'post; continue' inside for-loop bodies
static AST *rewriteContinueWithPost(AST *node, AST *postStmt) {
    if (!node || astNoRoomFor(node)) return NULL;
    // A continue inside a nested loop belongs to that loop, not to this one.
    // Inner loops are parsed (and an inner `for` lowered to a WHILE, its own
    // continues already given its own post step) before the enclosing `for`
    // rewrites its body, so descending into one would also run the enclosing
    // loop's post step on every inner continue: the outer counter skipped
    // values or ran past its bound. switch (AST_CASE / AST_CASE_BRANCH) is
    // not a loop, so a continue inside a switch inside a for is still
    // rewritten.
    switch (node->type) {
        case AST_WHILE:
        case AST_REPEAT:
        case AST_FOR_TO:
        case AST_FOR_DOWNTO:
            return node;
        default:
            break;
    }
    if (node->type == AST_CONTINUE) {
        AST *comp = newASTNode(AST_COMPOUND, NULL);
        addChild(comp, copyAST(postStmt));
        addChild(comp, newASTNode(AST_CONTINUE, node->token));
        return comp;
    }
    // Recurse. Reattach parent links on every splice: when a CONTINUE child is
    // replaced by the new COMPOUND above, plain slot assignment would leave the
    // compound's parent NULL, orphaning the copied post-statement from the scope
    // chain -- semantic's upward walk then can't see the loop variable's decl and
    // reports a bogus "identifier not in scope" whenever the same name is bound
    // anywhere else in the program.
    if (astOwnLeft(node)) {
        node->left = rewriteContinueWithPost(node->left, postStmt);
        if (node->left) node->left->parent = node;
    }
    node->right = rewriteContinueWithPost(node->right, postStmt);
    if (node->right) node->right->parent = node;
    node->extra = rewriteContinueWithPost(node->extra, postStmt);
    if (node->extra) node->extra->parent = node;
    for (int i = 0; i < node->child_count; i++) {
        if (node->children[i]) {
            node->children[i] = rewriteContinueWithPost(node->children[i], postStmt);
            if (node->children[i]) node->children[i]->parent = node;
        }
    }
    return node;
}

// Unescape standard escape sequences within a string literal segment
static char *reaUnescapeString(const char *src, size_t len, size_t *out_len) {
    char *buf = (char *)malloc(len + 1);
    if (!buf) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        char c = src[i];
        if (c == '\\' && i + 1 < len) {
            char n = src[++i];
            switch (n) {
                case 'n': buf[j++] = '\n'; break;
                case 'r': buf[j++] = '\r'; break;
                case 't': buf[j++] = '\t'; break;
                case '\\': buf[j++] = '\\'; break;
                case 0x27: buf[j++] = 0x27; break;
                case '"': buf[j++] = '"'; break;
                case 'x':
                case 'X': {
                    int val = 0;
                    size_t digits = 0;
                    while (i + 1 < len && digits < 2) {
                        char h = src[i + 1];
                        if ((h >= '0' && h <= '9') || (h >= 'a' && h <= 'f') || (h >= 'A' && h <= 'F')) {
                            i++;
                            digits++;
                            val = val * 16 + (h >= '0' && h <= '9' ? h - '0' : (h & 0x5f) - 'A' + 10);
                        } else {
                            break;
                        }
                    }
                    if (digits > 0) {
                        buf[j++] = (char)val;
                    } else {
                        buf[j++] = '\\';
                        buf[j++] = n;
                    }
                    break;
                }
                default:
                    if (n >= '0' && n <= '7') {
                        int val = n - '0';
                        size_t digits = 1;
                        while (i + 1 < len && digits < 3 && src[i + 1] >= '0' && src[i + 1] <= '7') {
                            val = (val << 3) + (src[++i] - '0');
                            digits++;
                        }
                        buf[j++] = (char)val;
                    } else {
                        // Preserve unknown escape sequences verbatim
                        buf[j++] = '\\';
                        buf[j++] = n;
                    }
                    break;
            }
        } else {
            buf[j++] = c;
        }
    }
    buf[j] = '\0';
    if (out_len) *out_len = j;
    return buf;
}

static AST *parseStringLiteralSequence(ReaParser *p) {
    int startLine = p->current.line;
    size_t totalLen = 0;
    size_t capacity = 0;
    char *buffer = NULL;
    bool haveSegment = false;
    bool charCandidate = false;

    while (p->current.type == REA_TOKEN_STRING) {
        size_t tokenLen = p->current.length;
        if (tokenLen < 2) {
            free(buffer);
            return NULL;
        }
        size_t innerLen = tokenLen - 2;
        size_t unescapedLen = 0;
        char *segment = reaUnescapeString(p->current.start + 1, innerLen, &unescapedLen);
        if (!segment) {
            free(buffer);
            return NULL;
        }

        size_t required = totalLen + unescapedLen + 1;
        if (required > capacity) {
            size_t newCap = capacity ? capacity : 16;
            while (required > newCap) {
                newCap *= 2;
            }
            char *resized = (char *)realloc(buffer, newCap);
            if (!resized) {
                free(buffer);
                free(segment);
                return NULL;
            }
            buffer = resized;
            capacity = newCap;
        }

        if (unescapedLen > 0) {
            memcpy(buffer + totalLen, segment, unescapedLen);
        }
        totalLen += unescapedLen;
        free(segment);

        charCandidate = !haveSegment && p->current.start[0] == '\'';
        haveSegment = true;

        reaAdvance(p);
    }

    if (!haveSegment) {
        free(buffer);
        return NULL;
    }

    if (capacity == 0) {
        buffer = (char *)malloc(1);
        if (!buffer) {
            return NULL;
        }
        capacity = 1;
    }
    buffer[totalLen] = '\0';

    Token *tok = (Token *)calloc(1, sizeof(Token));
    if (!tok) {
        free(buffer);
        return NULL;
    }
    tok->type = TOKEN_STRING_CONST;
    tok->value = buffer;
    tok->length = totalLen;
    tok->line = startLine;
    tok->column = 0;
    tok->is_char_code = false;
    tok->char_code_value = 0;

    AST *node = newASTNode(AST_STRING, tok);
    node->i_val = (int)totalLen;
    setTypeAST(node, reaLiteralType(buffer, totalLen, charCandidate));
    return node;
}

// Parses an expression optionally followed by formatting specifiers.
static AST *parseWriteArgument(ReaParser *p) {
    int expr_line = p->current.line;
    AST *expr = parseExpression(p);
    if (!expr || p->current.type != REA_TOKEN_COLON) return expr;
    int field[2] = {0, -1}; // the width, and the digits after the point
    for (int i = 0; i < 2 && p->current.type == REA_TOKEN_COLON; i++) {
        reaAdvance(p);
        bool whole = p->current.type == REA_TOKEN_NUMBER;
        for (size_t k = 0; whole && k < p->current.length; k++) whole = isdigit((unsigned char)p->current.start[k]);
        if (!whole) {
            reaExpected(p, i ? "a whole number, the digits after the point, after ':'"
                             : "a whole number, the width, after ':'");
            return expr;
        }
        field[i] = atoi(p->current.start);
        reaAdvance(p);
    }
    char fmtbuf[32];
    snprintf(fmtbuf, sizeof(fmtbuf), "%d,%d", field[0], field[1]);
    Token *fmtTok = newToken(TOKEN_STRING_CONST, fmtbuf, expr_line, 0);
    AST *fmtNode = newASTNode(AST_FORMATTED_EXPR, fmtTok);
    setLeft(fmtNode, expr);
    setTypeAST(fmtNode, TYPE_UNKNOWN);
    return fmtNode;
}

/* The arguments of a call, whose '(' is the current token: values with ',' between them. */
static AST *parseArguments(ReaParser *p, bool ofWrite) {
    reaAdvance(p); // consume '('
    AST *args = newASTNode(AST_COMPOUND, NULL);
    if (p->current.type == REA_TOKEN_RIGHT_PAREN) {
        reaAdvance(p);
        return args;
    }
    for (;;) {
        AST *arg = ofWrite ? parseWriteArgument(p) : parseExpression(p);
        if (!arg) return args;
        addChild(args, arg);
        if (p->current.type != REA_TOKEN_COMMA) break;
        reaAdvance(p);
    }
    reaExpect(p, REA_TOKEN_RIGHT_PAREN, "',' or ')' after an argument");
    return args;
}

/* Puts them into the call, behind what it has already. */
static void takeArguments(AST *call, AST *args) {
    if (!args) return;
    for (int i = 0; i < args->child_count; i++) {
        addChild(call, args->children[i]);
        args->children[i] = NULL;
    }
    args->child_count = 0;
    freeAST(args);
}

/* What follows an object or an array: `.field`, `.method(...)` and `[index]`, any number of them. */
static AST *parseMembers(ReaParser *p, AST *node) {
    while (p->current.type == REA_TOKEN_DOT || p->current.type == REA_TOKEN_LEFT_BRACKET) {
        if (p->current.type == REA_TOKEN_LEFT_BRACKET) {
            node = parseArrayAccess(p, node);
            continue;
        }
        reaAdvance(p); // consume '.'
        Token *nameTok = tokenIsNameToken(p->current.type) ? copyCurrentTokenAsIdentifier(p) : NULL;
        if (!nameTok) {
            reaExpected(p, "the name of a field or a method after '.'");
            break;
        }
        reaAdvance(p); // consume the name
        if (p->current.type == REA_TOKEN_LEFT_PAREN) {
            // The object is what the call belongs to, and its first argument as well.
            AST *args = parseArguments(p, false);
            AST *call = newASTNode(AST_PROCEDURE_CALL, nameTok);
            setLeft(call, node);
            addChild(call, node);
            takeArguments(call, args);
            node = call;
        } else {
            AST *fieldVar = newASTNode(AST_VARIABLE, nameTok);
            AST *access = newASTNode(AST_FIELD_ACCESS, nameTok);
            setLeft(access, node);
            setRight(access, fieldVar);
            node = access;
        }
    }
    return node;
}

static int isTypeKeywordToken(ReaTokenType t) {
    switch (t) {
        case REA_TOKEN_INT:
        case REA_TOKEN_INT64:
        case REA_TOKEN_INT32:
        case REA_TOKEN_INT16:
        case REA_TOKEN_INT8:
        case REA_TOKEN_UINT64:
        case REA_TOKEN_UINT32:
        case REA_TOKEN_UINT16:
        case REA_TOKEN_UINT8:
        case REA_TOKEN_FLOAT:
        case REA_TOKEN_FLOAT32:
        case REA_TOKEN_LONG_DOUBLE:
        case REA_TOKEN_CHAR:
        case REA_TOKEN_BYTE:
        case REA_TOKEN_WORD:
        case REA_TOKEN_BOOL:
            return 1;
        default:
            return 0;
    }
}

static bool tokenIsIdentifierLike(ReaTokenType t) {
    return t == REA_TOKEN_IDENTIFIER || t == REA_TOKEN_MATCH;
}

static bool tokenIsNameToken(ReaTokenType t) {
    return tokenIsIdentifierLike(t) || tokenIsTypeKeyword(t);
}

static Token *copyCurrentTokenAsIdentifier(ReaParser *p) {
    size_t len = (size_t)p->current.length;
    char *lex = (char *)malloc(len + 1);
    if (!lex) {
        return NULL;
    }
    memcpy(lex, p->current.start, len);
    lex[len] = '\0';
    Token *tok = newToken(TOKEN_IDENTIFIER, lex, p->current.line, 0);
    free(lex);
    return tok;
}

static VarType tokenTypeToVarType(ReaTokenType t) {
    switch (t) {
        case REA_TOKEN_INT:
        case REA_TOKEN_INT64: return TYPE_INT64;
        case REA_TOKEN_INT32: return TYPE_INT32;
        case REA_TOKEN_INT16: return TYPE_INT16;
        case REA_TOKEN_INT8:  return TYPE_INT8;
        case REA_TOKEN_UINT64: return TYPE_UINT64;
        case REA_TOKEN_UINT32: return TYPE_UINT32;
        case REA_TOKEN_UINT16: return TYPE_UINT16;
        case REA_TOKEN_UINT8:  return TYPE_UINT8;
        case REA_TOKEN_FLOAT: return TYPE_DOUBLE;
        case REA_TOKEN_FLOAT32: return TYPE_FLOAT;
        case REA_TOKEN_LONG_DOUBLE: return TYPE_LONG_DOUBLE;
        case REA_TOKEN_CHAR: return TYPE_CHAR;
        case REA_TOKEN_BYTE: return TYPE_BYTE;
        case REA_TOKEN_WORD: return TYPE_WORD;
        case REA_TOKEN_BOOL: return TYPE_BOOLEAN;
        default: return TYPE_UNKNOWN;
    }
}

static AST *parseFactor(ReaParser *p) {
    if (reaNestedTooDeeply(p)) return NULL;
    // Prefix increment/decrement
    if (p->current.type == REA_TOKEN_PLUS_PLUS || p->current.type == REA_TOKEN_MINUS_MINUS) {
        int line = p->current.line;
        int is_inc = (p->current.type == REA_TOKEN_PLUS_PLUS);
        reaAdvance(p);
        AST *target = parseFactor(p);
        if (!target) return NULL;
        if (!(target->type == AST_VARIABLE || target->type == AST_FIELD_ACCESS || target->type == AST_ARRAY_ACCESS || target->type == AST_DEREFERENCE)) {
            reaGiveUp(p, line, "Parse error: increment/decrement requires a variable (lvalue)");
            return NULL;
        }
        // Build 'target += 1' or 'target -= 1'
        Token *oneTok = newToken(TOKEN_INTEGER_CONST, "1", line, 0);
        AST *oneNode = newASTNode(AST_NUMBER, oneTok);
        setTypeAST(oneNode, TYPE_INT64);
        oneNode->i_val = 1;
        Token *opTok = newToken(is_inc ? TOKEN_PLUS : TOKEN_MINUS, is_inc ? "+" : "-", line, 0);
        AST *assign = newASTNode(AST_ASSIGN, opTok);
        setLeft(assign, target);
        setRight(assign, oneNode);
        setTypeAST(assign, target->var_type);
        return assign;
    }
    if (p->current.type == REA_TOKEN_SPAWN) {
        int line = p->current.line;
        reaAdvance(p); // consume 'spawn'
        AST *call = parseFactor(p);
        if (!call) return NULL;
        if (call->type != AST_PROCEDURE_CALL) {
            reaGiveUp(p, line, "spawn expects procedure call, as in 'spawn work()'");
            return NULL;
        }
        AST *node = newThreadSpawn(call);
        setTypeAST(node, TYPE_INT64);
        return node;
    }
    if (isTypeKeywordToken(p->current.type) && reaPeekToken(p).type == REA_TOKEN_LEFT_PAREN) {
        // A conversion: int(x)
        VarType type = tokenTypeToVarType(p->current.type);
        Token *tok = copyCurrentTokenAsIdentifier(p);
        if (!tok) return NULL;
        reaAdvance(p); // consume the type keyword
        reaAdvance(p); // consume '('
        AST *expr = parseExpression(p);
        if (!expr) return NULL;
        reaExpect(p, REA_TOKEN_RIGHT_PAREN, "')' after the value to convert");
        AST *call = newASTNode(AST_PROCEDURE_CALL, tok);
        addChild(call, expr);
        setTypeAST(call, type);
        return call;
    }
    if (p->current.type == REA_TOKEN_SUPER) {
        // super(...) or super.method(...)
        int line = p->current.line;
        reaAdvance(p); // consume 'super'
        const char *parent = p->currentParentClassName;
        if (!parent || p->inStatic) {
            reaGiveUp(p, line, "'super' is for the methods of a class that extends another");
            return NULL;
        }
        Token *nameTok = NULL;
        AST *args = NULL;
        if (p->current.type == REA_TOKEN_LEFT_PAREN) {
            // The parent's constructor goes by the name of its class.
            args = parseArguments(p, false);
            nameTok = newToken(TOKEN_IDENTIFIER, parent, line, 0);
        } else {
            if (!reaExpect(p, REA_TOKEN_DOT, "'(' or '.' after 'super'")) return NULL;
            if (!tokenIsIdentifierLike(p->current.type)) {
                reaExpected(p, "the name of a method after 'super.'");
                return NULL;
            }
            size_t ln = strlen(parent) + 1 + p->current.length + 1;
            char *mangled = (char*)malloc(ln);
            if (!mangled) return NULL;
            snprintf(mangled, ln, "%s.%.*s", parent, (int)p->current.length, p->current.start);
            nameTok = newToken(TOKEN_IDENTIFIER, mangled, line, 0);
            free(mangled);
            reaAdvance(p); // consume method name
            if (p->current.type != REA_TOKEN_LEFT_PAREN) {
                const char *name = strchr(nameTok->value, '.') + 1;
                char what[2 * MAX_SYMBOL_LENGTH + 80];
                snprintf(what, sizeof(what), "'(' after 'super.%.*s' (a field of the parent is 'my.%.*s')",
                         MAX_SYMBOL_LENGTH, name, MAX_SYMBOL_LENGTH, name);
                reaExpected(p, what);
                return NULL;
            }
            args = parseArguments(p, false);
        }
        AST *call = newASTNode(AST_PROCEDURE_CALL, nameTok);
        // Prepend implicit 'myself' and flag the node, so that the semantic analysis knows it is there
        Token *selfTok = newToken(TOKEN_IDENTIFIER, "myself", line, 0);
        AST *selfVar = newASTNode(AST_VARIABLE, selfTok);
        setTypeAST(selfVar, TYPE_POINTER);
        addChild(call, selfVar);
        call->i_val = 1; // mark as super call containing implicit 'myself'
        takeArguments(call, args);
        setTypeAST(call, TYPE_UNKNOWN);
        return parseMembers(p, call);
    }
    if (p->current.type == REA_TOKEN_NEW) {
        // new ClassName(args) -> AST_NEW(token=ClassName, children=args)
        reaAdvance(p); // consume 'new'
        Token *clsTok = tokenIsIdentifierLike(p->current.type) ? copyCurrentTokenAsIdentifier(p) : NULL;
        if (!clsTok) {
            reaExpected(p, "the name of a class after 'new'");
            return NULL;
        }
        reaAdvance(p); // consume class name
        AST *node = newASTNode(AST_NEW, clsTok);
        if (p->current.type == REA_TOKEN_LEFT_PAREN) takeArguments(node, parseArguments(p, false));
        setTypeAST(node, TYPE_POINTER);
        // Optional record-literal initializer: new Class { field: value, ... }.
        // Semantically identical to `new Class()` followed by assigning each named
        // field. Stored on the node's `extra` slot as an AST_COMPOUND of AST_ASSIGN
        // (left = AST_VARIABLE field name, right = value), matching the shape the
        // compiler's field-init path consumes. Partial sets are allowed (unset
        // fields keep their default initializers) and a trailing comma is tolerated.
        if (p->current.type == REA_TOKEN_LEFT_BRACE) {
            reaAdvance(p); // consume '{'
            AST *inits = newASTNode(AST_COMPOUND, NULL);
            setExtra(node, inits);
            while (p->current.type != REA_TOKEN_RIGHT_BRACE) {
                Token *fieldTok = tokenIsNameToken(p->current.type) ? copyCurrentTokenAsIdentifier(p) : NULL;
                if (!fieldTok) {
                    reaExpected(p, "the name of a field");
                    return node;
                }
                reaAdvance(p); // consume field name
                if (!reaExpect(p, REA_TOKEN_COLON, "':' after the name of the field")) return node;
                AST *value = parseExpression(p);
                if (!value) return node;
                AST *fieldVar = newASTNode(AST_VARIABLE, fieldTok);
                AST *fieldAssign = newASTNode(AST_ASSIGN, newToken(TOKEN_ASSIGN, ":", fieldTok->line, 0));
                setLeft(fieldAssign, fieldVar);
                setRight(fieldAssign, value);
                addChild(inits, fieldAssign);
                if (p->current.type != REA_TOKEN_COMMA) break;
                reaAdvance(p);
            }
            reaExpect(p, REA_TOKEN_RIGHT_BRACE, "',' or '}' after the value of a field");
        }
        return parseMembers(p, node); // new Class().method(...) or a field of it
    }
    if (p->current.type == REA_TOKEN_LEFT_BRACKET) {
        reaAdvance(p); // consume '['
        AST *literal = newASTNode(AST_ARRAY_LITERAL, NULL);
        setTypeAST(literal, TYPE_ARRAY);
        while (p->current.type != REA_TOKEN_RIGHT_BRACKET) { // which may follow a last ','
            AST *element = parseExpression(p);
            if (!element) return literal;
            addChild(literal, element);
            if (p->current.type != REA_TOKEN_COMMA) break;
            reaAdvance(p);
        }
        reaExpect(p, REA_TOKEN_RIGHT_BRACKET, "',' or ']' after an element of the array");
        return literal;
    }
    if (p->current.type == REA_TOKEN_NUMBER) {
        size_t len = p->current.length;
        const char *start = p->current.start;
        TokenType ttype = TOKEN_INTEGER_CONST;
        VarType vtype = TYPE_INT64;
        char fromBinary[24];

        if (len > 2 && start[0] == '0' && (start[1] == 'x' || start[1] == 'X')) {
            start += 2;
            len -= 2;
            ttype = TOKEN_HEX_CONST;
        } else if (len > 2 && start[0] == '0' && (start[1] == 'b' || start[1] == 'B')) {
            unsigned long long value = 0;
            for (size_t i = 2; i < len; i++) {
                if (start[i] == '_') continue;
                if (value >> 63) {
                    reaGiveUp(p, p->current.line, "this binary number has more than 64 digits");
                    return NULL;
                }
                value = value << 1 | (unsigned)(start[i] - '0');
            }
            snprintf(fromBinary, sizeof(fromBinary), "%llX", value);
            start = fromBinary;
            len = strlen(fromBinary);
            ttype = TOKEN_HEX_CONST;
        } else {
            for (size_t i = 0; i < len; i++) {
                if (start[i] == '.' || start[i] == 'e' || start[i] == 'E') {
                    ttype = TOKEN_REAL_CONST;
                    vtype = TYPE_DOUBLE;
                    break;
                }
            }
        }

        char *lex = (char *)malloc(len + 1);
        if (!lex) return NULL;
        size_t lj = 0;
        for (size_t li = 0; li < len; li++) {
            if (start[li] != '_') lex[lj++] = start[li]; // strip `_` digit separators
        }
        lex[lj] = '\0';

        const char *tooLarge = NULL;
        errno = 0;
        if (ttype == TOKEN_REAL_CONST) {
            if (isinf(strtod(lex, NULL))) tooLarge = "is too large for a float";
        } else {
            unsigned long long value = strtoull(lex, NULL, ttype == TOKEN_HEX_CONST ? 16 : 10);
            if (errno == ERANGE) tooLarge = "is too large: an integer has 64 bits";
            else if (ttype == TOKEN_INTEGER_CONST && value > INT64_MAX) vtype = TYPE_UINT64;
        }
        if (tooLarge) {
            char quoted[64], why[160];
            reaQuoteToken(&p->current, quoted, sizeof(quoted));
            snprintf(why, sizeof(why), "the number %s %s", quoted, tooLarge);
            reaGiveUp(p, p->current.line, why);
            free(lex);
            return NULL;
        }

        Token *tok = newToken(ttype, lex, p->current.line, 0);
        free(lex);
        AST *node = newASTNode(AST_NUMBER, tok);
        setTypeAST(node, vtype);
        reaAdvance(p);
        return node;
    } else if (p->current.type == REA_TOKEN_STRING) {
        return parseStringLiteralSequence(p);
    } else if (p->current.type == REA_TOKEN_TRUE || p->current.type == REA_TOKEN_FALSE) {
        TokenType tt = (p->current.type == REA_TOKEN_TRUE) ? TOKEN_TRUE : TOKEN_FALSE;
        char *lex = (char *)malloc(p->current.length + 1);
        if (!lex) return NULL;
        memcpy(lex, p->current.start, p->current.length);
        lex[p->current.length] = '\0';
        Token *tok = newToken(tt, lex, p->current.line, 0);
        free(lex);
        AST *node = newASTNode(AST_BOOLEAN, tok);
        setTypeAST(node, TYPE_BOOLEAN);
        node->i_val = (tt == TOKEN_TRUE) ? 1 : 0;
        reaAdvance(p);
        return node;
    } else if (p->current.type == REA_TOKEN_NIL) {
        Token *tok = newToken(TOKEN_NIL, "nil", p->current.line, 0);
        AST *node = newASTNode(AST_NIL, tok);
        setTypeAST(node, TYPE_NIL);
        freeToken(tok);
        reaAdvance(p);
        return node;
    } else if (tokenIsNameToken(p->current.type) || p->current.type == REA_TOKEN_MYSELF) {
        if (p->current.type == REA_TOKEN_MYSELF && (!p->currentClassName || p->inStatic)) {
            char quoted[16], why[96];
            reaQuoteToken(&p->current, quoted, sizeof(quoted));
            snprintf(why, sizeof(why), "%s is the object that a method belongs to: %s", quoted,
                     p->inStatic ? "a static member has none" : "there is none here");
            reaGiveUp(p, p->current.line, why);
            return NULL;
        }
        Token *tok = p->current.type == REA_TOKEN_MYSELF
                         ? newToken(TOKEN_IDENTIFIER, "myself", p->current.line, 0)
                         : copyCurrentTokenAsIdentifier(p);
        if (!tok) return NULL;
        reaAdvance(p); // consume identifier or keyword-name

        AST *callTypeArgs = NULL;
        if (p->current.type == REA_TOKEN_LESS && looksLikeCallTypeArguments(p)) {
            reaAdvance(p); // consume '<'
            callTypeArgs = parseCallTypeArgumentList(p);
            if (!callTypeArgs) {
                freeToken(tok);
                return NULL;
            }
        }
        if (p->current.type != REA_TOKEN_LEFT_PAREN) {
            AST *node = newASTNode(AST_VARIABLE, tok);
            setTypeAST(node, TYPE_UNKNOWN);
            if (callTypeArgs) {
                freeAST(callTypeArgs);
            }
            return parseMembers(p, node);
        }
        bool isWriteln = tok->value && strcasecmp(tok->value, "writeln") == 0;
        bool isWrite = isWriteln || (tok->value && strcasecmp(tok->value, "write") == 0);
        AST *args = parseArguments(p, isWrite);
        AST *call = NULL;
        if (isWrite) {
            p->writeLine = tok->line > 0 ? tok->line : 1;
            call = newASTNode(isWriteln ? AST_WRITELN : AST_WRITE, NULL);
            freeToken(tok);
        } else {
            call = newASTNode(AST_PROCEDURE_CALL, tok);
        }
        takeArguments(call, args);
        if (callTypeArgs) {
            call->extra = callTypeArgs;
            callTypeArgs->parent = call;
        }
        setTypeAST(call, TYPE_UNKNOWN);
        return parseMembers(p, call);
    } else if (p->current.type == REA_TOKEN_MINUS) {
        ReaToken op = p->current;
        reaAdvance(p);
        AST *right = parseFactor(p);
        if (!right) return NULL;
        if (right->type == AST_NUMBER && right->var_type == TYPE_UINT64) {
            // Only with its minus is 9223372036854775808 an int, the smallest one.
            if (strtoull(right->token->value, NULL, 10) > (unsigned long long)INT64_MAX + 1) {
                reaGiveUp(p, op.line, "the smallest integer is -9223372036854775808");
                return NULL;
            }
            setTypeAST(right, TYPE_INT64);
        }
        Token *tok = newToken(TOKEN_MINUS, "-", op.line, 0);
        AST *node = newASTNode(AST_UNARY_OP, tok);
        setLeft(node, right);
        setTypeAST(node, right->var_type);
        return node;
    } else if (p->current.type == REA_TOKEN_BANG) {
        ReaToken op = p->current;
        reaAdvance(p);
        AST *right = parseFactor(p);
        if (!right) return NULL;
        Token *tok = newToken(TOKEN_NOT, "!", op.line, 0);
        AST *node = newASTNode(AST_UNARY_OP, tok);
        setLeft(node, right);
        setTypeAST(node, TYPE_BOOLEAN);
        return node;
    } else if (p->current.type == REA_TOKEN_TILDE) {
        // ~x is x ^ -1
        int line = p->current.line;
        reaAdvance(p);
        AST *value = parseFactor(p);
        if (!value) return NULL;
        AST *ones = newASTNode(AST_NUMBER, newToken(TOKEN_INTEGER_CONST, "-1", line, 0));
        setTypeAST(ones, TYPE_INT64);
        ones->i_val = -1;
        AST *node = newASTNode(AST_BINARY_OP, newToken(TOKEN_XOR, "~", line, 0));
        setLeft(node, value);
        setRight(node, ones);
        setTypeAST(node, value->var_type == TYPE_UINT64 ? TYPE_UINT64 : TYPE_INT64);
        return node;
    } else if (p->current.type == REA_TOKEN_LEFT_PAREN) {
        reaAdvance(p);
        AST *expr = parseExpression(p);
        if (!expr || !reaExpect(p, REA_TOKEN_RIGHT_PAREN, "')' after the value in parentheses")) return expr;
        return parseMembers(p, expr);
    }
    // Postfix increment/decrement: handled after primary
    char what[96] = "a value";
    if (p->previous.length > 0) {
        char after[64];
        reaQuoteToken(&p->previous, after, sizeof(after));
        snprintf(what, sizeof(what), "a value after %s", after);
    }
    reaExpected(p, what);
    return NULL;
}

static TokenType mapOp(ReaTokenType t) {
    switch (t) {
        case REA_TOKEN_PLUS: return TOKEN_PLUS;
        case REA_TOKEN_MINUS: return TOKEN_MINUS;
        case REA_TOKEN_STAR: return TOKEN_MUL;
        case REA_TOKEN_SLASH: return TOKEN_SLASH;
        case REA_TOKEN_INT_DIV: return TOKEN_INT_DIV;
        case REA_TOKEN_PERCENT: return TOKEN_MOD;
        case REA_TOKEN_EQUAL_EQUAL: return TOKEN_EQUAL;
        case REA_TOKEN_BANG_EQUAL: return TOKEN_NOT_EQUAL;
        case REA_TOKEN_GREATER: return TOKEN_GREATER;
        case REA_TOKEN_GREATER_EQUAL: return TOKEN_GREATER_EQUAL;
        case REA_TOKEN_LESS: return TOKEN_LESS;
        case REA_TOKEN_LESS_EQUAL: return TOKEN_LESS_EQUAL;
        default: return TOKEN_UNKNOWN;
    }
}

static const char *opLexeme(TokenType t) {
    switch (t) {
        case TOKEN_PLUS: return "+";
        case TOKEN_MINUS: return "-";
        case TOKEN_MUL: return "*";
        case TOKEN_SLASH: return "/";
        case TOKEN_INT_DIV: return "div";
        case TOKEN_MOD: return "mod";
        case TOKEN_EQUAL: return "==";
        case TOKEN_NOT_EQUAL: return "!=";
        case TOKEN_GREATER: return ">";
        case TOKEN_GREATER_EQUAL: return ">=";
        case TOKEN_LESS: return "<";
        case TOKEN_LESS_EQUAL: return "<=";
        case TOKEN_ASSIGN: return "=";
        case TOKEN_SHL: return "<<";
        case TOKEN_SHR: return ">>";
        case TOKEN_AND: return "&";
        case TOKEN_OR: return "|";
        case TOKEN_XOR: return "^";
        default: return "";
    }
}

static VarType promoteRealBinaryType(VarType a, VarType b) {
    if (a == TYPE_LONG_DOUBLE || b == TYPE_LONG_DOUBLE) return TYPE_LONG_DOUBLE;
    if (a == TYPE_DOUBLE || b == TYPE_DOUBLE) return TYPE_DOUBLE;
    if (a == TYPE_FLOAT || b == TYPE_FLOAT) return TYPE_FLOAT;
    return TYPE_DOUBLE;
}

static VarType promoteIntegralBinaryType(VarType a, VarType b) {
    if (a == TYPE_UNKNOWN) return b == TYPE_UNKNOWN ? TYPE_INT32 : b;
    if (b == TYPE_UNKNOWN) return a;

    static const VarType order[] = {
        TYPE_INT64,
        TYPE_UINT64,
        TYPE_INT32,
        TYPE_UINT32,
        TYPE_INT16,
        TYPE_UINT16,
        TYPE_INT8,
        TYPE_UINT8,
        TYPE_WORD,
        TYPE_BYTE,
        TYPE_BOOLEAN,
        TYPE_CHAR
    };
    size_t count = sizeof(order) / sizeof(order[0]);
    for (size_t i = 0; i < count; i++) {
        VarType t = order[i];
        if (a == t || b == t) {
            return t;
        }
    }
    return TYPE_INT32;
}

static AST *parseTerm(ReaParser *p) {
    AST *node = parseFactor(p);
    // Handle postfix ++/-- on the parsed primary/lvalue
    if (node && (node->type == AST_VARIABLE || node->type == AST_FIELD_ACCESS || node->type == AST_ARRAY_ACCESS)) {
        if (p->current.type == REA_TOKEN_PLUS_PLUS || p->current.type == REA_TOKEN_MINUS_MINUS) {
            int line = p->current.line;
            int is_inc = (p->current.type == REA_TOKEN_PLUS_PLUS);
            reaAdvance(p);
            // Build ( (node += 1) - 1 )  or ( (node -= 1) + 1 ) to preserve old value
            Token *oneTok = newToken(TOKEN_INTEGER_CONST, "1", line, 0);
            AST *oneNode = newASTNode(AST_NUMBER, oneTok);
            setTypeAST(oneNode, TYPE_INT64);
            oneNode->i_val = 1;
            Token *opTok = newToken(is_inc ? TOKEN_PLUS : TOKEN_MINUS, is_inc ? "+" : "-", line, 0);
            AST *assign = newASTNode(AST_ASSIGN, opTok);
            setLeft(assign, node);
            setRight(assign, oneNode);
            setTypeAST(assign, node->var_type);

            Token *wrapTok = newToken(is_inc ? TOKEN_MINUS : TOKEN_PLUS, is_inc ? "-" : "+", line, 0);
            AST *wrap = newASTNode(AST_BINARY_OP, wrapTok);
            setLeft(wrap, assign);
            // right is constant 1 again
            Token *oneTok2 = newToken(TOKEN_INTEGER_CONST, "1", line, 0);
            AST *oneNode2 = newASTNode(AST_NUMBER, oneTok2);
            setTypeAST(oneNode2, TYPE_INT64);
            oneNode2->i_val = 1;
            setRight(wrap, oneNode2);
            setTypeAST(wrap, node->var_type);
            node = wrap;
        }
    }
    if (!node) return NULL;
    while (p->current.type == REA_TOKEN_STAR ||
           p->current.type == REA_TOKEN_SLASH ||
           p->current.type == REA_TOKEN_INT_DIV ||
           p->current.type == REA_TOKEN_PERCENT) {
        ReaToken op = p->current;
        reaAdvance(p);
        AST *right = parseFactor(p);
        if (!right) return NULL;
        VarType lt = node->var_type;
        VarType rt = right->var_type;
        TokenType tt = mapOp(op.type);
        bool leftReal = isRealType(lt);
        bool rightReal = isRealType(rt);
        Token *tok = newToken(tt, opLexeme(tt), op.line, 0);
        AST *bin = newASTNode(AST_BINARY_OP, tok);
        setLeft(bin, node);
        setRight(bin, right);
        VarType res;
        bool integerOnlyOp = (tt == TOKEN_INT_DIV || tt == TOKEN_MOD);
        bool forceReal = (tt == TOKEN_SLASH) || (!integerOnlyOp && (leftReal || rightReal));
        if (integerOnlyOp && (leftReal || rightReal)) {
            reaDiagf( "L%d: Operands for '%s' must be integers.\n",
                    op.line, tt == TOKEN_INT_DIV ? "div" : "mod");
            p->hadError = true;
        }
        if (forceReal) {
            res = promoteRealBinaryType(lt, rt);
        } else {
            res = promoteIntegralBinaryType(lt, rt);
        }
        setTypeAST(bin, res);
        node = bin;
    }
    return node;
}

static AST *parseAdditive(ReaParser *p) {
    AST *node = parseTerm(p);
    if (!node) return NULL;
    while (p->current.type == REA_TOKEN_PLUS || p->current.type == REA_TOKEN_MINUS) {
        ReaToken op = p->current;
        reaAdvance(p);
        AST *right = parseTerm(p);
        if (!right) return NULL;
        TokenType tt = mapOp(op.type);
        Token *tok = newToken(tt, opLexeme(tt), op.line, 0);
        AST *bin = newASTNode(AST_BINARY_OP, tok);
        setLeft(bin, node);
        setRight(bin, right);
        VarType lt = node->var_type;
        VarType rt = right->var_type;
        VarType res;
        bool leftReal = isRealType(lt);
        bool rightReal = isRealType(rt);
        if (tt == TOKEN_PLUS && (isPascalStringType(lt) || isPascalStringType(rt) ||
                                 isPascalCharType(lt) || isPascalCharType(rt))) {
            res = inferBinaryOpType(lt, rt);
        } else if (leftReal || rightReal) {
            res = promoteRealBinaryType(lt, rt);
        } else {
            res = promoteIntegralBinaryType(lt, rt);
        }
        setTypeAST(bin, res);
        node = bin;
    }
    return node;
}

static AST *parseShift(ReaParser *p) {
    AST *node = parseAdditive(p);
    if (!node) return NULL;
    while (p->current.type == REA_TOKEN_SHIFT_LEFT ||
           p->current.type == REA_TOKEN_SHIFT_RIGHT) {
        ReaToken op = p->current;
        reaAdvance(p);
        AST *right = parseAdditive(p);
        if (!right) return NULL;
        TokenType tt = (op.type == REA_TOKEN_SHIFT_LEFT) ? TOKEN_SHL : TOKEN_SHR;
        Token *tok = newToken(tt, tt == TOKEN_SHL ? "<<" : ">>", op.line, 0);
        AST *bin = newASTNode(AST_BINARY_OP, tok);
        setLeft(bin, node);
        setRight(bin, right);
        VarType lt = node->var_type;
        VarType rt = right->var_type;
        VarType res = (lt == TYPE_INT64 || rt == TYPE_INT64) ? TYPE_INT64 : TYPE_INT32;
        setTypeAST(bin, res);
        node = bin;
    }
    return node;
}

static AST *parseComparison(ReaParser *p) {
    AST *node = parseShift(p);
    if (!node) return NULL;
    while (p->current.type == REA_TOKEN_GREATER || p->current.type == REA_TOKEN_GREATER_EQUAL ||
           p->current.type == REA_TOKEN_LESS || p->current.type == REA_TOKEN_LESS_EQUAL) {
        ReaToken op = p->current;
        reaAdvance(p);
        AST *right = parseShift(p);
        if (!right) return NULL;
        TokenType tt = mapOp(op.type);
        Token *tok = newToken(tt, opLexeme(tt), op.line, 0);
        AST *bin = newASTNode(AST_BINARY_OP, tok);
        setLeft(bin, node);
        setRight(bin, right);
        setTypeAST(bin, TYPE_BOOLEAN);
        node = bin;
    }
    return node;
}

static AST *parseEquality(ReaParser *p) {
    AST *node = parseComparison(p);
    if (!node) return NULL;
    while (p->current.type == REA_TOKEN_EQUAL_EQUAL || p->current.type == REA_TOKEN_BANG_EQUAL) {
        ReaToken op = p->current;
        reaAdvance(p);
        AST *right = parseComparison(p);
        if (!right) return NULL;
        TokenType tt = mapOp(op.type);
        Token *tok = newToken(tt, opLexeme(tt), op.line, 0);
        AST *bin = newASTNode(AST_BINARY_OP, tok);
        setLeft(bin, node);
        setRight(bin, right);
        setTypeAST(bin, TYPE_BOOLEAN);
        node = bin;
    }
    return node;
}

static AST *parseBitwiseAnd(ReaParser *p) {
    AST *node = parseEquality(p);
    if (!node) return NULL;
    while (p->current.type == REA_TOKEN_AND) {
        ReaToken op = p->current;
        reaAdvance(p);
        AST *right = parseEquality(p);
        if (!right) return NULL;
        Token *tok = newToken(TOKEN_AND, "&", op.line, 0);
        AST *bin = newASTNode(AST_BINARY_OP, tok);
        setLeft(bin, node);
        setRight(bin, right);
        VarType lt = node->var_type;
        VarType rt = right->var_type;
        VarType res = (lt == TYPE_INT64 || rt == TYPE_INT64) ? TYPE_INT64 : TYPE_INT32;
        setTypeAST(bin, res);
        node = bin;
    }
    return node;
}

static AST *parseBitwiseXor(ReaParser *p) {
    AST *node = parseBitwiseAnd(p);
    if (!node) return NULL;
    while (p->current.type == REA_TOKEN_XOR) {
        ReaToken op = p->current;
        reaAdvance(p);
        AST *right = parseBitwiseAnd(p);
        if (!right) return NULL;
        const char *lexeme = (strncmp(op.start, "xor", op.length) == 0) ? "xor" : "^";
        Token *tok = newToken(TOKEN_XOR, lexeme, op.line, 0);
        AST *bin = newASTNode(AST_BINARY_OP, tok);
        setLeft(bin, node);
        setRight(bin, right);
        VarType lt = node->var_type;
        VarType rt = right->var_type;
        VarType res;
        if (lt == TYPE_BOOLEAN && rt == TYPE_BOOLEAN) {
            res = TYPE_BOOLEAN;
        } else if (lt == TYPE_INT64 || rt == TYPE_INT64) {
            res = TYPE_INT64;
        } else {
            res = TYPE_INT32;
        }
        setTypeAST(bin, res);
        node = bin;
    }
    return node;
}

static VarType promoteConditionalNumericType(VarType a, VarType b) {
    static const VarType order[] = {
        TYPE_LONG_DOUBLE,
        TYPE_DOUBLE,
        TYPE_FLOAT,
        TYPE_INT64,
        TYPE_UINT64,
        TYPE_INT32,
        TYPE_UINT32,
        TYPE_INT16,
        TYPE_UINT16,
        TYPE_INT8,
        TYPE_UINT8,
        TYPE_WORD,
        TYPE_BYTE
    };
    size_t count = sizeof(order) / sizeof(order[0]);
    for (size_t i = 0; i < count; i++) {
        VarType t = order[i];
        if (a == t || b == t) {
            return t;
        }
    }
    return TYPE_UNKNOWN;
}

static VarType resolveConditionalType(AST *thenExpr, AST *elseExpr, AST **typeDefSource) {
    VarType thenType = thenExpr ? thenExpr->var_type : TYPE_UNKNOWN;
    VarType elseType = elseExpr ? elseExpr->var_type : TYPE_UNKNOWN;

    if (thenType == elseType) {
        if (typeDefSource) {
            if (thenExpr && thenExpr->type_def) {
                *typeDefSource = thenExpr;
            } else if (elseExpr && elseExpr->type_def) {
                *typeDefSource = elseExpr;
            }
        }
        return thenType;
    }

    if (thenType == TYPE_UNKNOWN) {
        if (typeDefSource && elseExpr && elseExpr->type_def) {
            *typeDefSource = elseExpr;
        }
        return elseType;
    }
    if (elseType == TYPE_UNKNOWN) {
        if (typeDefSource && thenExpr && thenExpr->type_def) {
            *typeDefSource = thenExpr;
        }
        return thenType;
    }

    if ((thenType == TYPE_POINTER && elseType == TYPE_NIL) ||
        (thenType == TYPE_NIL && elseType == TYPE_POINTER)) {
        if (typeDefSource) {
            AST *source = (thenType == TYPE_POINTER) ? thenExpr : elseExpr;
            if (source && source->type_def) {
                *typeDefSource = source;
            }
        }
        return TYPE_POINTER;
    }

    if (thenType == TYPE_POINTER && elseType == TYPE_POINTER) {
        if (typeDefSource) {
            if (thenExpr && thenExpr->type_def) {
                *typeDefSource = thenExpr;
            } else if (elseExpr && elseExpr->type_def) {
                *typeDefSource = elseExpr;
            }
        }
        return TYPE_POINTER;
    }

    if (isPascalStringType(thenType) || isPascalStringType(elseType) ||
        isPascalCharType(thenType) || isPascalCharType(elseType)) {
        return inferBinaryOpType(thenType, elseType);
    }

    if (thenType == TYPE_CHAR && elseType == TYPE_CHAR) {
        return TYPE_CHAR;
    }

    if (thenType == TYPE_BOOLEAN && elseType == TYPE_BOOLEAN) {
        return TYPE_BOOLEAN;
    }

    VarType numeric = promoteConditionalNumericType(thenType, elseType);
    if (numeric != TYPE_UNKNOWN) {
        return numeric;
    }

    return thenType;
}

static AST *parseConditional(ReaParser *p) {
    AST *condition = parseLogicalOr(p);
    if (!condition) {
        return NULL;
    }

    if (p->current.type != REA_TOKEN_QUESTION) {
        return condition;
    }

    ReaToken question = p->current;
    reaAdvance(p); // consume '?'

    AST *thenBranch = parseAssignment(p);
    if (!thenBranch) {
        return NULL;
    }

    if (!reaExpect(p, REA_TOKEN_COLON, "':' and another value after the one after '?'")) return NULL;

    AST *elseBranch = parseAssignment(p);
    if (!elseBranch) {
        return NULL;
    }

    Token *tok = newToken(TOKEN_IF, "?", question.line, 0);
    AST *node = newASTNode(AST_TERNARY, tok);
    setLeft(node, condition);
    setRight(node, thenBranch);
    setExtra(node, elseBranch);

    AST *typeDefSource = NULL;
    VarType resolved = resolveConditionalType(thenBranch, elseBranch, &typeDefSource);
    setTypeAST(node, resolved);
    if (typeDefSource && typeDefSource->type_def) {
        node->type_def = copyAST(typeDefSource->type_def);
    } else if (resolved == TYPE_POINTER) {
        if (thenBranch && thenBranch->type_def) {
            node->type_def = copyAST(thenBranch->type_def);
        } else if (elseBranch && elseBranch->type_def) {
            node->type_def = copyAST(elseBranch->type_def);
        }
    }

    return node;
}

static AST *parseAssignment(ReaParser *p) {
    if (reaNestedTooDeeply(p)) return NULL;
    // Highest precedence: handle assignment right-associatively
    AST *left = parseConditional(p);
    if (!left) return NULL;
    TokenType assignType;
    switch (p->current.type) {
        case REA_TOKEN_EQUAL:         assignType = TOKEN_ASSIGN; break;
        case REA_TOKEN_PLUS_EQUAL:    assignType = TOKEN_PLUS; break;
        case REA_TOKEN_MINUS_EQUAL:   assignType = TOKEN_MINUS; break;
        case REA_TOKEN_STAR_EQUAL:    assignType = TOKEN_MUL; break;
        case REA_TOKEN_SLASH_EQUAL:   assignType = TOKEN_SLASH; break;
        case REA_TOKEN_PERCENT_EQUAL: assignType = TOKEN_MOD; break;
        case REA_TOKEN_SHIFT_LEFT_EQUAL:  assignType = TOKEN_SHL; break;
        case REA_TOKEN_SHIFT_RIGHT_EQUAL: assignType = TOKEN_SHR; break;
        case REA_TOKEN_AND_EQUAL:     assignType = TOKEN_AND; break;
        case REA_TOKEN_OR_EQUAL:      assignType = TOKEN_OR; break;
        case REA_TOKEN_XOR_EQUAL:     assignType = TOKEN_XOR; break;
        default: return left;
    }
    int line = p->current.line;
    if (left->type != AST_VARIABLE && left->type != AST_FIELD_ACCESS && left->type != AST_ARRAY_ACCESS) {
        char op[16], why[96];
        reaQuoteToken(&p->current, op, sizeof(op));
        snprintf(why, sizeof(why), "what stands before %s is not a variable, a field or an array element", op);
        reaGiveUp(p, line, why);
        return NULL;
    }
    reaAdvance(p); // consume the operator
    AST *value = parseAssignment(p);
    if (!value) return NULL;
    AST *node = newASTNode(AST_ASSIGN, newToken(assignType, opLexeme(assignType), line, 0));
    setLeft(node, left);
    setRight(node, value);
    setTypeAST(node, left->var_type);
    return node;
}

static const char *const kWriteHasNoValue = "'write' and 'writeln' give no value: each is a statement of its own";

/* A value that something is done with. */
static AST *parseExpression(ReaParser *p) {
    int outer = p->writeLine;
    p->writeLine = 0;
    AST *value = parseAssignment(p);
    if (p->writeLine > 0) reaGiveUp(p, p->writeLine, kWriteHasNoValue);
    p->writeLine = outer;
    return value;
}

/* An expression that is a statement, as an assignment or a call is. */
static AST *parseExpressionStatement(ReaParser *p) {
    p->writeLine = 0;
    AST *expr = parseAssignment(p);
    if (p->writeLine > 0 && expr && expr->type != AST_WRITELN && expr->type != AST_WRITE) {
        reaGiveUp(p, p->writeLine, kWriteHasNoValue);
    }
    p->writeLine = 0;
    return expr;
}

static AST *parseBitwiseOr(ReaParser *p) {
    AST *node = parseBitwiseXor(p);
    if (!node) return NULL;
    while (p->current.type == REA_TOKEN_OR) {
        ReaToken op = p->current;
        reaAdvance(p);
        AST *right = parseBitwiseXor(p);
        if (!right) return NULL;
        const char *lexeme = (strncmp(op.start, "or", op.length) == 0) ? "or" : "|";
        Token *tok = newToken(TOKEN_OR, lexeme, op.line, 0);
        AST *bin = newASTNode(AST_BINARY_OP, tok);
        setLeft(bin, node);
        setRight(bin, right);
        VarType lt = node->var_type;
        VarType rt = right->var_type;
        VarType res;
        if (lt == TYPE_BOOLEAN && rt == TYPE_BOOLEAN) {
            res = TYPE_BOOLEAN;
        } else if (lt == TYPE_INT64 || rt == TYPE_INT64) {
            res = TYPE_INT64;
        } else {
            res = TYPE_INT32;
        }
        setTypeAST(bin, res);
        node = bin;
    }
    return node;
}

static AST *parseLogicalAnd(ReaParser *p) {
    AST *node = parseBitwiseOr(p);
    if (!node) return NULL;
    while (p->current.type == REA_TOKEN_AND_AND) {
        ReaToken op = p->current;
        reaAdvance(p);
        AST *right = parseBitwiseOr(p);
        if (!right) return NULL;
        Token *tok = newToken(TOKEN_AND, "&&", op.line, 0);
        AST *bin = newASTNode(AST_BINARY_OP, tok);
        setLeft(bin, node);
        setRight(bin, right);
        setTypeAST(bin, TYPE_BOOLEAN);
        node = bin;
    }
    return node;
}

static AST *parseLogicalOr(ReaParser *p) {
    AST *node = parseLogicalAnd(p);
    if (!node) return NULL;
    while (p->current.type == REA_TOKEN_OR_OR) {
        ReaToken op = p->current;
        reaAdvance(p);
        AST *right = parseLogicalAnd(p);
        if (!right) return NULL;
        Token *tok = newToken(TOKEN_OR, "||", op.line, 0);
        AST *bin = newASTNode(AST_BINARY_OP, tok);
        setLeft(bin, node);
        setRight(bin, right);
        setTypeAST(bin, TYPE_BOOLEAN);
        node = bin;
    }
    return node;
}

static VarType mapType(ReaTokenType t) {
    switch (t) {
        case REA_TOKEN_INT:
        case REA_TOKEN_INT64: return TYPE_INT64;
        case REA_TOKEN_INT32: return TYPE_INT32;
        case REA_TOKEN_INT16: return TYPE_INT16;
        case REA_TOKEN_INT8:  return TYPE_INT8;
        case REA_TOKEN_UINT64: return TYPE_UINT64;
        case REA_TOKEN_UINT32: return TYPE_UINT32;
        case REA_TOKEN_UINT16: return TYPE_UINT16;
        case REA_TOKEN_UINT8:  return TYPE_UINT8;
        case REA_TOKEN_FLOAT: return TYPE_DOUBLE;
        case REA_TOKEN_FLOAT32: return TYPE_FLOAT;
        case REA_TOKEN_LONG_DOUBLE: return TYPE_LONG_DOUBLE;
        case REA_TOKEN_CHAR: return TYPE_CHAR;
        case REA_TOKEN_BYTE: return TYPE_BYTE;
        case REA_TOKEN_WORD: return TYPE_WORD;
        case REA_TOKEN_STR: return TYPE_UNICODE_STRING;
        case REA_TOKEN_TEXT: return TYPE_FILE;
        case REA_TOKEN_MSTREAM: return TYPE_MEMORYSTREAM;
        case REA_TOKEN_BOOL: return TYPE_BOOLEAN;
        case REA_TOKEN_VOID: return TYPE_VOID;
        default: return TYPE_VOID;
    }
}

static const char *typeName(ReaTokenType t) {
    switch (t) {
        case REA_TOKEN_INT: return "int";
        case REA_TOKEN_INT64: return "int64";
        case REA_TOKEN_INT32: return "int32";
        case REA_TOKEN_INT16: return "int16";
        case REA_TOKEN_INT8: return "int8";
        case REA_TOKEN_UINT64: return "uint64";
        case REA_TOKEN_UINT32: return "uint32";
        case REA_TOKEN_UINT16: return "uint16";
        case REA_TOKEN_UINT8: return "uint8";
        case REA_TOKEN_FLOAT: return "float";
        case REA_TOKEN_FLOAT32: return "float32";
        case REA_TOKEN_LONG_DOUBLE: return "longdouble";
        case REA_TOKEN_CHAR: return "char";
        case REA_TOKEN_BYTE: return "byte";
        case REA_TOKEN_WORD: return "word";
        case REA_TOKEN_STR: return "str";
        case REA_TOKEN_TEXT: return "text";
        case REA_TOKEN_MSTREAM: return "mstream";
        case REA_TOKEN_BOOL: return "bool";
        case REA_TOKEN_VOID: return "void";
        default: return "";
    }
}

/* `int, Pair<str, int>>`: the types up to the '>', as children of `list`; false after an error. */
static bool parseTypeArguments(ReaParser *p, AST *list) {
    while (p->current.type != REA_TOKEN_GREATER || list->child_count > 0) {
        AST *argType = parsePointerParamType(p);
        if (!argType) return false;
        addChild(list, argType);
        if (p->current.type != REA_TOKEN_COMMA) break;
        reaAdvance(p);
    }
    return reaExpect(p, REA_TOKEN_GREATER, "',' or '>' after a type");
}

static void parseTypeArgumentsIfPresent(ReaParser *p, AST *typeRef) {
    if (!typeRef || typeRef->type != AST_TYPE_REFERENCE) return;
    if (p->current.type != REA_TOKEN_LESS) return;
    reaAdvance(p); // consume '<'
    parseTypeArguments(p, typeRef);
}

static AST *parseCallTypeArgumentList(ReaParser *p) {
    AST *list = newASTNode(AST_COMPOUND, NULL);
    if (parseTypeArguments(p, list)) return list;
    freeAST(list);
    return NULL;
}

static bool tokenIsTypeKeyword(ReaTokenType t) {
    switch (t) {
        case REA_TOKEN_INT:
        case REA_TOKEN_INT64:
        case REA_TOKEN_INT32:
        case REA_TOKEN_INT16:
        case REA_TOKEN_INT8:
        case REA_TOKEN_UINT64:
        case REA_TOKEN_UINT32:
        case REA_TOKEN_UINT16:
        case REA_TOKEN_UINT8:
        case REA_TOKEN_FLOAT:
        case REA_TOKEN_FLOAT32:
        case REA_TOKEN_LONG_DOUBLE:
        case REA_TOKEN_CHAR:
        case REA_TOKEN_BYTE:
        case REA_TOKEN_WORD:
        case REA_TOKEN_STR:
        case REA_TOKEN_TEXT:
        case REA_TOKEN_MSTREAM:
        case REA_TOKEN_BOOL:
        case REA_TOKEN_VOID:
            return true;
        default:
            return false;
    }
}

/* Whether types and nothing else come up to the '>' that ends what a '<' began, which `lexer` has
 * read; it is left behind that '>'. `a < b && c > (d)` is two comparisons. */
static bool skipTypeArguments(ReaLexer *lexer) {
    for (int depth = 1; depth > 0;) {
        ReaToken tok = reaNextToken(lexer);
        if (tok.type == REA_TOKEN_LESS) {
            depth++;
        } else if (tok.type == REA_TOKEN_GREATER) {
            depth--;
        } else if (tok.type != REA_TOKEN_COMMA && !tokenIsNameToken(tok.type)) {
            return false;
        }
    }
    return true;
}

/* At a '<' behind a name: whether it begins the type arguments of a call, `f<int>(x)`. */
static bool looksLikeCallTypeArguments(ReaParser *p) {
    ReaLexer ahead = p->lexer;
    return skipTypeArguments(&ahead) && reaNextToken(&ahead).type == REA_TOKEN_LEFT_PAREN;
}

/* Whether the current token names something: a variable, a field, a parameter. The name of a type
 * can do that too (`str text;`), but not with another name behind it (`int int x`). */
static bool reaAtName(ReaParser *p) {
    if (tokenIsIdentifierLike(p->current.type)) return true;
    return tokenIsTypeKeyword(p->current.type) && !tokenIsNameToken(reaPeekToken(p).type);
}

/* Whether a declaration begins here, and not an expression: a type with a name behind it. What is
 * no such thing but can't be an expression either is one too: its error says more. */
static bool reaAtDeclaration(ReaParser *p) {
    ReaTokenType next = reaPeekToken(p).type;
    if (next == REA_TOKEN_LEFT_PAREN) {
        /* `Widget (*fp)(int);`, a pointer to a function. Every other `name(` is a call, also where
         * the name is that of a class: names don't differ by case, so that a function `widget` has
         * the name of `class Widget`. (A class's constructor, `Widget(int x) { ... }`, is read by
         * the class body, which doesn't ask here.) */
        return reaPeekToken2(p).type == REA_TOKEN_STAR || p->current.type == REA_TOKEN_VOID;
    }
    if (tokenIsTypeKeyword(p->current.type)) {
        switch (next) {
            // A variable by the name of a type
            case REA_TOKEN_EQUAL:
            case REA_TOKEN_PLUS_EQUAL:
            case REA_TOKEN_MINUS_EQUAL:
            case REA_TOKEN_STAR_EQUAL:
            case REA_TOKEN_SLASH_EQUAL:
            case REA_TOKEN_PERCENT_EQUAL:
            case REA_TOKEN_SHIFT_LEFT_EQUAL:
            case REA_TOKEN_SHIFT_RIGHT_EQUAL:
            case REA_TOKEN_AND_EQUAL:
            case REA_TOKEN_OR_EQUAL:
            case REA_TOKEN_XOR_EQUAL:
            case REA_TOKEN_PLUS_PLUS:
            case REA_TOKEN_MINUS_MINUS:
            case REA_TOKEN_DOT:
                return false;
            case REA_TOKEN_LEFT_BRACKET: {
                // An element of one, `text[2] = 'x';`, or the slip `int[3] a;`
                ReaLexer ahead = p->lexer;
                ReaToken tok;
                int depth = 0;
                do {
                    tok = reaNextToken(&ahead);
                    if (tok.type == REA_TOKEN_LEFT_BRACKET) depth++;
                    if (tok.type == REA_TOKEN_RIGHT_BRACKET) depth--;
                } while (depth > 0 && tok.type != REA_TOKEN_EOF);
                return tokenIsNameToken(reaNextToken(&ahead).type);
            }
            default:
                return true;
        }
    }
    if (!tokenIsIdentifierLike(p->current.type)) return false;
    if (tokenIsNameToken(next)) return true;
    if (next == REA_TOKEN_LESS) {
        // `List<int> x;`, but not `show<int>(3);`
        ReaLexer ahead = p->lexer;
        reaNextToken(&ahead);
        if (!skipTypeArguments(&ahead)) return false;
        return reaNextToken(&ahead).type != REA_TOKEN_LEFT_PAREN || reaNextToken(&ahead).type == REA_TOKEN_STAR;
    }
    if (next == REA_TOKEN_DOT) {
        // `Shapes.Point p;`
        ReaLexer ahead = p->lexer;
        reaNextToken(&ahead);
        ReaToken type = reaNextToken(&ahead);
        if (tokenIsIdentifierLike(type.type) && tokenIsIdentifierLike(reaNextToken(&ahead).type)) {
            char quoted[80], why[160];
            reaQuoteToken(&type, quoted, sizeof(quoted));
            snprintf(why, sizeof(why), "a type is named without its module: write %s", quoted);
            reaGiveUp(p, p->current.line, why);
        }
        return false;
    }
    if (next != REA_TOKEN_STAR) return false;
    char name[256];
    snprintf(name, sizeof(name), "%.*s", (int)p->current.length, p->current.start);
    AST *type = lookupType(name);
    if (type && !type->token && type->type == AST_VARIABLE) freeAST(type); // made for a builtin type, not the table's own
    return type != NULL;
}

static bool looksLikeMatchStatement(ReaParser *p) {
    ReaLexer saved = p->lexer;
    ReaToken tok = reaNextToken(&saved); // first token after 'match'
    int parenDepth = 0;
    int bracketDepth = 0;
    while (tok.type != REA_TOKEN_EOF) {
        switch (tok.type) {
            case REA_TOKEN_LEFT_PAREN:
                parenDepth++;
                break;
            case REA_TOKEN_RIGHT_PAREN:
                if (parenDepth > 0) parenDepth--;
                break;
            case REA_TOKEN_LEFT_BRACKET:
                bracketDepth++;
                break;
            case REA_TOKEN_RIGHT_BRACKET:
                if (bracketDepth > 0) bracketDepth--;
                break;
            case REA_TOKEN_LEFT_BRACE:
                if (parenDepth == 0 && bracketDepth == 0) {
                    return true;
                }
                return false;
            case REA_TOKEN_EQUAL:
            case REA_TOKEN_PLUS_EQUAL:
            case REA_TOKEN_MINUS_EQUAL:
            case REA_TOKEN_STAR_EQUAL:
            case REA_TOKEN_SLASH_EQUAL:
            case REA_TOKEN_PERCENT_EQUAL:
            case REA_TOKEN_SHIFT_LEFT_EQUAL:
            case REA_TOKEN_SHIFT_RIGHT_EQUAL:
            case REA_TOKEN_AND_EQUAL:
            case REA_TOKEN_OR_EQUAL:
            case REA_TOKEN_XOR_EQUAL:
            case REA_TOKEN_PLUS_PLUS:
            case REA_TOKEN_MINUS_MINUS:
            case REA_TOKEN_SEMICOLON:
                return false;
            default:
                break;
        }
        tok = reaNextToken(&saved);
    }
    return false;
}

/* `T<int>` where T is a type parameter. */
static void reaRefuseTypeArguments(ReaParser *p, const Token *name) {
    if (p->current.type != REA_TOKEN_LESS) return;
    char why[MAX_SYMBOL_LENGTH + 64];
    snprintf(why, sizeof(why), "Generic parameter '%s' cannot specify type arguments", name->value);
    reaGiveUp(p, name->line, why);
}

static AST *parsePointerParamType(ReaParser *p) {
    if (reaNestedTooDeeply(p)) return NULL;

    ReaToken tok = p->current;
    VarType mapped = mapType(tok.type);

    if (tok.type == REA_TOKEN_VOID) {
        const char *name = typeName(tok.type);
        Token *typeTok = newToken(TOKEN_IDENTIFIER, name, tok.line, 0);
        AST *typeNode = newASTNode(AST_TYPE_IDENTIFIER, typeTok);
        setTypeAST(typeNode, TYPE_VOID);
        reaAdvance(p);
        return typeNode;
    }

    if (mapped != TYPE_VOID) {
        const char *name = typeName(tok.type);
        Token *typeTok = newToken(TOKEN_IDENTIFIER, name, tok.line, 0);
        AST *typeNode = newASTNode(AST_TYPE_IDENTIFIER, typeTok);
        setTypeAST(typeNode, mapped);
        reaAdvance(p);
        return typeNode;
    }

    if (tokenIsIdentifierLike(tok.type)) {
        char *lex = (char *)malloc(tok.length + 1);
        if (!lex) return NULL;
        memcpy(lex, tok.start, tok.length);
        lex[tok.length] = '\0';
        Token *typeTok = newToken(TOKEN_IDENTIFIER, lex, tok.line, 0);
        free(lex);
        if (isGenericTypeParam(p, typeTok->value)) {
            AST *genericNode = newASTNode(AST_TYPE_REFERENCE, typeTok);
            setTypeAST(genericNode, TYPE_UNKNOWN);
            reaAdvance(p);
            reaRefuseTypeArguments(p, typeTok);
            return genericNode;
        }
        AST *refNode = newASTNode(AST_TYPE_REFERENCE, typeTok);
        setTypeAST(refNode, TYPE_RECORD);
        reaAdvance(p);
        parseTypeArgumentsIfPresent(p, refNode);
        return refNode;
    }

    reaExpected(p, "the name of a type");
    return NULL;
}

static AST *parseFunctionPointerParamTypes(ReaParser *p) {
    if (!reaExpect(p, REA_TOKEN_LEFT_PAREN, "'(' and the types of the parameters of the function pointer")) return NULL;
    AST *params = newASTNode(AST_COMPOUND, NULL);
    if (p->current.type == REA_TOKEN_VOID && reaPeekToken(p).type == REA_TOKEN_RIGHT_PAREN) {
        reaAdvance(p); // `(void)`: no parameters
    }
    while (p->current.type != REA_TOKEN_RIGHT_PAREN || params->child_count > 0) {
        AST *typeNode = parsePointerParamType(p);
        if (!typeNode) {
            freeAST(params);
            return NULL;
        }
        addChild(params, typeNode);
        if (p->current.type != REA_TOKEN_COMMA) break;
        reaAdvance(p);
    }
    if (!reaExpect(p, REA_TOKEN_RIGHT_PAREN, "',' or ')' after the type of a parameter")) {
        freeAST(params);
        return NULL;
    }
    return params;
}

static AST *buildProcPointerType(AST *returnType, AST *paramList) {
    AST *procType = newASTNode(AST_PROC_PTR_TYPE, NULL);
    setTypeAST(procType, TYPE_POINTER);

    if (paramList) {
        if (paramList->child_count > 0) {
            procType->children = paramList->children;
            procType->child_count = paramList->child_count;
            procType->child_capacity = paramList->child_capacity;
            astTakeDepth(procType, paramList);
            for (int i = 0; i < procType->child_count; i++) {
                if (procType->children[i]) {
                    procType->children[i]->parent = procType;
                }
            }
            paramList->children = NULL;
            paramList->child_count = 0;
            paramList->child_capacity = 0;
        }
        freeAST(paramList);
    }

    if (returnType) {
        
        setRight(procType, returnType);
    }
    return procType;
}

static AST *parsePointerVariableAfterName(ReaParser *p, Token *nameTok, AST *baseType) {
    if (!reaExpect(p, REA_TOKEN_RIGHT_PAREN, "')' after the name of the function pointer")) return NULL;

    AST *paramTypes = parseFunctionPointerParamTypes(p);
    if (!paramTypes) return NULL;

    AST *pointerType = buildProcPointerType(baseType, paramTypes);
    AST *varDecl = newASTNode(AST_VAR_DECL, NULL);
    AST *varNode = newASTNode(AST_VARIABLE, nameTok);
    setTypeAST(varNode, TYPE_POINTER);
    addChild(varDecl, varNode);
    setRight(varDecl, pointerType);
    setTypeAST(varDecl, TYPE_POINTER);

    if (p->current.type == REA_TOKEN_EQUAL) {
        reaAdvance(p);
        AST *init = parseExpression(p);
        setLeft(varDecl, init);
    }

    return varDecl;
}

/* ------------------------------------------------------------------ */
/* Constant class-field default values (`int count = 0;` in a class)   */
/* ------------------------------------------------------------------ */

/* A declared field default must be a compile-time constant: the construction
 * path (pscal-core's emitDefaultFieldInitializers) compiles the field decl's
 * `left` expression into every `new T()` and every unset field of
 * `new T { ... }`. Allow literals, the (again constant) array literal, and
 * constant unary/binary expressions over them; reject anything that reads
 * another field, `myself`, or calls a function -- those have evaluation-order
 * and purity concerns and belong in a constructor or a `new T { field: value }`
 * initializer. Mirrors aetherFieldDefaultIsConstant (aether FIELD-003). */
static bool reaFieldDefaultIsConstant(const AST *e) {
    if (!e || astNoRoomFor(e)) return false;
    switch (e->type) {
        case AST_NUMBER:
        case AST_STRING:
        case AST_BOOLEAN:
        case AST_NIL:
            return true;
        case AST_UNARY_OP:
            return reaFieldDefaultIsConstant(e->left);
        case AST_BINARY_OP:
            return reaFieldDefaultIsConstant(e->left) &&
                   reaFieldDefaultIsConstant(e->right);
        case AST_ARRAY_LITERAL:
            for (int i = 0; i < e->child_count; i++) {
                if (!reaFieldDefaultIsConstant(e->children[i])) return false;
            }
            return true;
        default:
            return false;
    }
}

/* Type-check a constant field default against the field's declared type. An
 * int default widens into a real field; a field type we do not model precisely
 * stays permissive (the constant guard above still applies) so inference gaps
 * never raise a false type error. Mirrors aetherFieldDefaultTypeMatches. */
static bool reaFieldDefaultTypeMatches(VarType fieldType, const AST *e) {
    if (!e) return false;
    VarType et = e->var_type;
    if (isIntegerFamilyType(fieldType)) {
        return isIntegerFamilyType(et);
    }
    if (isRealType(fieldType)) {
        return isRealType(et) || isIntegerFamilyType(et);
    }
    if (isPascalStringType(fieldType) || isPascalCharType(fieldType)) {
        return isPascalStringType(et) || isPascalCharType(et);
    }
    if (fieldType == TYPE_BOOLEAN) {
        return et == TYPE_BOOLEAN;
    }
    if (fieldType == TYPE_ARRAY) {
        return et == TYPE_ARRAY || et == TYPE_NIL;
    }
    /* A class-typed/record field is a pointer; only `nil` is a valid constant. */
    if (fieldType == TYPE_POINTER || fieldType == TYPE_RECORD || fieldType == TYPE_ENUM) {
        return et == TYPE_NIL;
    }
    return true;
}

bool reaIsConstantDefault(const AST *value) {
    return reaFieldDefaultIsConstant(value);
}

/* What a type is called in Rea. */
const char *reaKindName(VarType type) {
    static const struct { VarType type; const char *name; } kNames[] = {
        {TYPE_INT64, "int"}, {TYPE_INT32, "int32"}, {TYPE_INT16, "int16"}, {TYPE_INT8, "int8"}, {TYPE_BYTE, "byte"},
        {TYPE_WORD, "word"}, {TYPE_UINT64, "uint64"}, {TYPE_UINT32, "uint32"}, {TYPE_UINT16, "uint16"}, {TYPE_UINT8, "uint8"},
        {TYPE_DOUBLE, "float"}, {TYPE_REAL, "float"}, {TYPE_FLOAT, "float32"}, {TYPE_LONG_DOUBLE, "long double"},
        {TYPE_CHAR, "char"}, {TYPE_WIDECHAR, "char"}, {TYPE_STRING, "str"}, {TYPE_UNICODE_STRING, "str"},
        {TYPE_BOOLEAN, "bool"}, {TYPE_NIL, "nil"}, {TYPE_ARRAY, "array"}, {TYPE_POINTER, "object"}, {TYPE_RECORD, "object"},
        {TYPE_FILE, "text"}, {TYPE_MEMORYSTREAM, "mstream"},
    };
    for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); i++) {
        if (kNames[i].type == type) return kNames[i].name;
    }
    return varTypeToString(type);
}

/* Whether `value` can be what a field of `type` holds at first; `why` says what is wrong with it if not.
 * The same rules as aether's FIELD-003 (ast_parser.c parseTypeDecl). */
bool reaDefaultFits(const AST *value, VarType type, char *why, size_t size) {
    if (!reaFieldDefaultIsConstant(value)) {
        snprintf(why, size, "class field defaults must be compile-time constants (e.g. = 0, = \"\", = true); "
                            "set computed values in a constructor or with 'new T { field: value }'.");
        return false;
    }
    /* Arrays: only the empty literal `= []` is a supported default (it matches
     * the zero-initialized field). A populated array literal cannot be applied
     * by the construction path, so reject it instead of silently dropping the
     * values. */
    if (type == TYPE_ARRAY && value->type == AST_ARRAY_LITERAL && value->child_count > 0) {
        snprintf(why, size, "only an empty array default (= []) is supported for array fields; "
                            "populate array fields in a constructor or method.");
        return false;
    }
    if (!reaFieldDefaultTypeMatches(type, value)) {
        snprintf(why, size, "field default type mismatch: a field of type %s cannot begin as %s.", reaKindName(type),
                 reaKindName(value->var_type));
        return false;
    }
    return true;
}

/* The value after `=` in `int count = <value>;` directly in a class. NULL, and the field keeps the value of
 * its type, after an error. */
static AST *reaValidateFieldDefault(ReaParser *p, AST *defExpr, VarType fieldType, int eqLine) {
    if (!defExpr || p->hadError) {
        if (!p->hadError) {
            reaDiagf("L%d: expected a constant default value after '=' in class field declaration.\n",
                     eqLine);
            p->hadError = true;
        }
        if (defExpr) freeAST(defExpr);
        return NULL;
    }
    if (!reaFieldDefaultIsConstant(defExpr)) {
        // Names of constants, in an expression perhaps
        ReaNameKind kind = REA_NAME_CONSTANT;
        const Token *name = NULL;
        bool known = reaFillInConstants(p, defExpr, &kind, &name);
        if (!known && kind != REA_NAME_VARIABLE) return defExpr; // a module's constant, perhaps: the checker knows
        Value v = known ? evaluateConstantDeclaration(defExpr, fieldType) : makeVoid();
        becomeLiteral(defExpr, &v);
        freeValue(&v);
    }
    char why[256];
    if (!reaDefaultFits(defExpr, fieldType, why, sizeof(why))) {
        reaDiagf("L%d: %s\n", eqLine, why);
        freeAST(defExpr);
        p->hadError = true;
        return NULL;
    }
    return defExpr;
}

/* Rows, `[[1, 2], [3, 4]]`, become one list, as the array holds its values. */
static bool reaJoinRows(ReaParser *p, AST *type, int dimension, AST *row, AST *all, const char *name, int line) {
    int room = type->children[dimension]->right->i_val + 1;
    bool isRow = row->type == AST_ARRAY_LITERAL;
    if (!isRow || row->child_count != room) {
        // The first dimension may have fewer rows than there is room for: the rest keep their default values.
        if (!isRow || dimension > 0 || row->child_count > room) {
            char found[32] = "a single value";
            if (isRow) snprintf(found, sizeof(found), "%d", row->child_count);
            char why[MAX_SYMBOL_LENGTH + 160];
            if (dimension > 0) snprintf(why, sizeof(why), "each row of '%s' has %d values here, and this one has %s", name, room, found);
            else snprintf(why, sizeof(why), "'%s' has room for %d rows, and there are %s", name, room, found);
            reaGiveUp(p, line, why);
            return false;
        }
    }
    for (int i = 0; i < row->child_count; i++) {
        AST *value = row->children[i];
        if (dimension + 1 < type->child_count) {
            if (!reaJoinRows(p, type, dimension + 1, value, all, name, line)) return false;
        } else {
            addChild(all, value);
            row->children[i] = NULL;
        }
    }
    return true;
}

/* The value that a declaration gives to an array of a fixed size: a list must have no more values than there is
 * room for. */
static AST *reaFitArrayValues(ReaParser *p, AST *type, AST *value, const char *name, int line) {
    if (!value || value->type != AST_ARRAY_LITERAL || !type || type->type != AST_ARRAY_TYPE || type->child_count == 0) {
        return value;
    }
    long long room = 1;
    for (int i = 0; i < type->child_count; i++) room *= type->children[i]->right->i_val + 1LL;
    if (type->child_count > 1 && value->child_count > 0 && value->children[0]->type == AST_ARRAY_LITERAL) {
        AST *all = newASTNode(AST_ARRAY_LITERAL, NULL);
        setTypeAST(all, TYPE_ARRAY);
        reaJoinRows(p, type, 0, value, all, name, line);
        freeAST(value);
        return all;
    }
    if (value->child_count > room) {
        char why[MAX_SYMBOL_LENGTH + 100];
        snprintf(why, sizeof(why), "'%s' has room for %lld values, and there are %d", name, room, value->child_count);
        reaGiveUp(p, line, why);
    }
    return value;
}

/* A type by its name: a class, whose variables hold references to objects, an alias or a type parameter. */
static AST *reaNamedType(ReaParser *p, VarType *vtype) {
    AST *typeNode = NULL;
    char *lex = (char *)malloc(p->current.length + 1);
    if (!lex) return NULL;
    memcpy(lex, p->current.start, p->current.length);
    lex[p->current.length] = '\0';
    Token *typeRefTok = newToken(TOKEN_IDENTIFIER, lex, p->current.line, 0);
    free(lex);

    bool isGeneric = isGenericTypeParam(p, typeRefTok->value);
    AST *resolvedType = isGeneric ? NULL : lookupType(typeRefTok->value);
    bool treatAsPointer = false;
    VarType resolvedVarType = TYPE_UNKNOWN;
    if (resolvedType) {
        resolvedVarType = resolvedType->var_type;
        if (resolvedType->type == AST_RECORD_TYPE ||
            resolvedVarType == TYPE_RECORD ||
            resolvedVarType == TYPE_POINTER) {
            treatAsPointer = true;
        } else {
            treatAsPointer = false;
        }
    } else if (!isGeneric) {
        resolvedVarType = TYPE_UNKNOWN;
    }

    if (treatAsPointer) {
        AST *refNode = newASTNode(AST_TYPE_REFERENCE, typeRefTok);
        setTypeAST(refNode, TYPE_RECORD);
        AST *ptrNode = newASTNode(AST_POINTER_TYPE, NULL);
        setTypeAST(ptrNode, TYPE_POINTER);
        setRight(ptrNode, refNode);
        typeNode = ptrNode;
        *vtype = TYPE_POINTER;
    } else {
        AST *refNode = newASTNode(AST_TYPE_REFERENCE, typeRefTok);
        if (resolvedVarType == TYPE_VOID) resolvedVarType = TYPE_UNKNOWN;
        setTypeAST(refNode, resolvedVarType);
        typeNode = refNode;
        *vtype = resolvedVarType;
    }

    /* rea_lookupType fabricates a transient AST_VARIABLE node (token-less)
     * for builtin type names; those are ours to free. Anything else is the
     * type table's own AST — freeing it would leave a dangling entry. */
    if (resolvedType && !resolvedType->token && resolvedType->type == AST_VARIABLE) {
        freeAST(resolvedType);
    }

    reaAdvance(p); // consume type identifier
    return typeNode;
}

static AST *parseVarDecl(ReaParser *p) {
    // Allow constructor shorthand: inside a class, the constructor may omit
    // the return type and start directly with the class name, e.g.:
    //   ClassName(arg1, arg2) { ... }
    // Detect this before normal type parsing by peeking at the next
    // non-whitespace character. If it is an opening parenthesis and the
    // identifier matches the current class name, treat it as a constructor
    // with an implicit void return type.
    if (tokenIsIdentifierLike(p->current.type) && p->currentClassName) {
        size_t len = p->current.length;
        if (strlen(p->currentClassName) == len &&
            strncasecmp(p->current.start, p->currentClassName, len) == 0) {
            size_t look = p->lexer.pos;
            const char *src = p->lexer.source;
            while (src[look] == ' ' || src[look] == '\t' ||
                   src[look] == '\r' || src[look] == '\n') {
                look++;
            }
            if (src[look] == '(') {
                char *lex = (char *)malloc(len + 1);
                if (!lex) return NULL;
                memcpy(lex, p->current.start, len);
                lex[len] = '\0';
                Token *nameTok = newToken(TOKEN_IDENTIFIER, lex, p->current.line, 0);
                free(lex);
                reaAdvance(p); // consume constructor name
                return parseFunctionDecl(p, nameTok, NULL, TYPE_VOID, -1, false);
            }
        }
    }

    ReaTokenType typeTok = p->current.type;
    VarType vtype = mapType(typeTok);

    AST *typeNode = NULL;
    if (typeTok == REA_TOKEN_VOID) {
        // Procedures: void name(...)
        reaAdvance(p); // consume 'void'
        Token *nameTok = tokenIsIdentifierLike(p->current.type) ? copyCurrentTokenAsIdentifier(p) : NULL;
        if (!nameTok) {
            reaExpected(p, "the name of a function after 'void'");
            return NULL;
        }
        reaAdvance(p); // consume identifier
        if (p->current.type == REA_TOKEN_LEFT_PAREN || p->current.type == REA_TOKEN_LESS) {
            int idx = reaNextMethodIndex(p);
            return parseFunctionDecl(p, nameTok, NULL, TYPE_VOID, idx, false);
        }
        reaGiveUp(p, nameTok->line, "Variable cannot have type void");
        return NULL;
    } else if (vtype != TYPE_VOID) {
        // Built-in type keyword
        const char *tname = typeName(typeTok);
        Token *typeToken = newToken(TOKEN_IDENTIFIER, tname, p->current.line, 0);
        typeNode = newASTNode(AST_TYPE_IDENTIFIER, typeToken);
        setTypeAST(typeNode, vtype);
        reaAdvance(p); // consume type keyword
    } else if (tokenIsIdentifierLike(p->current.type)) {
        typeNode = reaNamedType(p, &vtype);
        if (!typeNode) return NULL;
    } else {
        reaExpected(p, "a type");
        return NULL;
    }

    if (p->current.type == REA_TOKEN_LESS) {
        if (typeNode && typeNode->type == AST_TYPE_REFERENCE) {
            parseTypeArgumentsIfPresent(p, typeNode);
        } else if (typeNode && typeNode->type == AST_POINTER_TYPE && typeNode->right) {
            parseTypeArgumentsIfPresent(p, typeNode->right);
        }
    }

    char wantsName[160]; // for the message
    {
        char after[64];
        reaQuoteToken(&p->previous, after, sizeof(after));
        bool untyped = p->currentClassName && p->current.type == REA_TOKEN_LEFT_PAREN; // `area() { ... }`
        snprintf(wantsName, sizeof(wantsName), "%s %s%s",
                 untyped ? "a type before the name of the method" : "a name after the type", after,
                 untyped ? " ('void' if it returns nothing)"
                 : p->current.type == REA_TOKEN_LEFT_BRACKET ? " (the size of an array follows its name: 'int a[3];')" : "");
    }

    AST *baseType = copyAST(typeNode); // what each later name in the list copies
    AST *compound = newASTNode(AST_COMPOUND, NULL);
    compound->i_val = 1; // mark as declaration group wrapper
    // Mark as global scope only when parsing at the top level
    compound->is_global_scope = p->functionDepth == 0 && (!p->currentClassName || p->inStatic);

    AST *result = NULL;
    for (bool first = true;; first = false) {
        AST *nameType = first ? typeNode : copyAST(baseType);
        // A pointer to a function: `int (*f)(int)`
        bool pointer = p->current.type == REA_TOKEN_LEFT_PAREN && reaPeekToken(p).type == REA_TOKEN_STAR;
        if (pointer) {
            reaAdvance(p); // consume '('
            reaAdvance(p); // consume '*'
        }
        Token *nameTok = reaAtName(p) ? copyCurrentTokenAsIdentifier(p) : NULL;
        if (!nameTok) {
            reaExpected(p, pointer ? "the name of a function pointer after '*'" : first ? wantsName : "a name after ','");
            break;
        }
        reaAdvance(p); // consume identifier

        if (pointer) {
            if (p->current.type == REA_TOKEN_LEFT_PAREN) {
                // A function that returns one: `int (*choose(int which))(int) { ... }`
                int idxPtr = reaNextMethodIndex(p);
                result = parseFunctionDecl(p, nameTok, nameType, vtype, idxPtr, true);
                break;
            }
            AST *varDecl = parsePointerVariableAfterName(p, nameTok, nameType);
            if (!varDecl) break;
            addChild(compound, varDecl);
        } else {
            VarType vtype_local = vtype;
            AST *varType = nameType;
            if (p->current.type == REA_TOKEN_LEFT_BRACKET) {
                varType = parseArrayType(p, varType, &vtype_local, true);
            }

            if (first && (p->current.type == REA_TOKEN_LEFT_PAREN || p->current.type == REA_TOKEN_LESS)) {
                int idx2 = reaNextMethodIndex(p);
                result = parseFunctionDecl(p, nameTok, varType, vtype_local, idx2, false);
                break;
            }

            AST *var = newASTNode(AST_VARIABLE, nameTok);
            setTypeAST(var, vtype_local);

            AST *init = NULL;
            if (p->current.type == REA_TOKEN_EQUAL) {
                int eqLine = p->current.line;
                reaAdvance(p);
                init = parseExpression(p);
                /* Directly inside a class body this VAR_DECL is a field and the
                 * initializer is a constant field default: pscal-core's
                 * emitDefaultFieldInitializers applies the decl's `left` at every
                 * `new` (unset fields of `new T { ... }` included; constructors and
                 * later assignments simply overwrite it). Enforce the FIELD-003
                 * constant boundary here exactly as aether does. Locals
                 * (functionDepth > 0) and globals (no class) are unrestricted. */
                if (p->currentClassName && p->functionDepth == 0 && !p->inStatic) {
                    init = reaValidateFieldDefault(p, init, vtype_local, eqLine);
                } else {
                    init = reaFitArrayValues(p, varType, init, nameTok->value, eqLine);
                }
            }

            AST *decl = newASTNode(AST_VAR_DECL, NULL);
            addChild(decl, var);
            setLeft(decl, init);
            setRight(decl, varType);
            setTypeAST(decl, vtype_local);
            addChild(compound, decl);
        }

        // A field is no name of its own: it is read through its object
        if (!p->currentClassName || p->functionDepth > 0 || p->inStatic) reaNoteName(p, nameTok->value, false, NULL);

        if (p->current.type != REA_TOKEN_COMMA) {
            char what[MAX_SYMBOL_LENGTH + 64];
            snprintf(what, sizeof(what), "',' or ';' after the declaration of '%s'", nameTok->value);
            if (!reaExpect(p, REA_TOKEN_SEMICOLON, what)) break;
            freeAST(baseType);
            if (compound->child_count == 1) {
                AST *only = compound->children[0];
                compound->children[0] = NULL;
                freeAST(compound);
                return only;
            }
            return compound;
        }
        reaAdvance(p); // consume ','
    }

    // A function, or an error
    freeAST(compound);
    freeAST(baseType);
    return result;
}

/* The place of the next function in the table of its class's methods, -1 for one that is no method. */
static int reaNextMethodIndex(ReaParser *p) {
    return p->currentClassName && p->functionDepth == 0 && !p->inStatic ? p->currentMethodIndex++ : -1;
}

/* A static member is a variable or a function like those outside of classes, by a name that no program can write:
 * `count` of `class Shape` is `Shape$count`. */
static void reaNameStatic(Token *name, const char *cls) {
    size_t length = strlen(cls) + 1 + strlen(name->value) + 1;
    char *full = (char *)malloc(length);
    if (!full) return;
    snprintf(full, length, "%s$%s", cls, name->value);
    free(name->value);
    name->value = full;
    name->length = strlen(full);
}

static AST *parseFunction(ReaParser *p, Token *nameTok, AST *typeNode, VarType vtype, int methodIndex, bool pointerWrapped);

static AST *parseFunctionDecl(ReaParser *p, Token *nameTok, AST *typeNode, VarType vtype, int methodIndex, bool pointerWrapped) {
    int tries = p->tries, breakTries = p->breakTries, loopTries = p->loopTries;
    p->tries = p->breakTries = p->loopTries = 0;
    AST *function = parseFunction(p, nameTok, typeNode, vtype, methodIndex, pointerWrapped);
    p->tries = tries;
    p->breakTries = breakTries;
    p->loopTries = loopTries;
    return function;
}

/* Whether a function's body has a `return`, or something else that keeps it from getting to its end: a `throw`, a
 * halt() or a loop without an end. */
static bool reaMayReturn(const AST *node) {
    if (!node || astNoRoomFor(node) || node->type == AST_FUNCTION_DECL || node->type == AST_PROCEDURE_DECL) return false;
    if (node->type == AST_RETURN) return true;
    if (node->type == AST_WHILE && node->left && node->left->type == AST_BOOLEAN && node->left->i_val) return true;
    if (node->type == AST_PROCEDURE_CALL && node->token && node->token->value &&
        (strcmp(node->token->value, "__rea_throw") == 0 || strcasecmp(node->token->value, "halt") == 0)) return true;
    if (reaMayReturn(node->left) || reaMayReturn(node->right) || reaMayReturn(node->extra)) return true;
    for (int i = 0; i < node->child_count; i++) {
        if (reaMayReturn(node->children[i])) return true;
    }
    return false;
}

/* Whether `Node.Node` is what this name says: a constructor. */
static bool reaMakes(const char *name) {
    const char *dot = strchr(name, '.');
    return dot && strlen(dot + 1) == (size_t)(dot - name) && strncasecmp(name, dot + 1, (size_t)(dot - name)) == 0;
}

static AST *parseFunction(ReaParser *p, Token *nameTok, AST *typeNode, VarType vtype, int methodIndex, bool pointerWrapped) {
    
    VarType prevType = p->currentFunctionType;
    int prevDepth = p->functionDepth;
    // A function inside a method is not one itself: only the method can call it, by its bare name
    const char *cls = prevDepth == 0 && !p->inStatic ? p->currentClassName : NULL;
    if (prevDepth == 0 && p->inStatic) reaNameStatic(nameTok, p->currentClassName);
    p->currentFunctionType = vtype;
    int names = reaOpenNames(p); // after an error the rest of them end with the parser
    if (++p->functionDepth > MAX_ROUTINE_LEVELS) {
        char why[80];
        snprintf(why, sizeof(why), "functions are declared inside one another more than %d deep", MAX_ROUTINE_LEVELS);
        reaGiveUp(p, nameTok ? nameTok->line : p->current.line, why);
        p->currentFunctionType = prevType;
        p->functionDepth = prevDepth;
        return NULL;
    }

    // If inside a class, mangle function name to ClassName.method
    if (cls && nameTok && nameTok->value) {
        const AST *result = typeNode && typeNode->type == AST_POINTER_TYPE ? typeNode->right : typeNode;
        bool itself = result && result->type == AST_TYPE_REFERENCE && result->token &&
                      strcasecmp(result->token->value, cls) == 0;
        if (vtype != TYPE_VOID && !itself && strcasecmp(nameTok->value, cls) == 0) {
            reaDiagf("L%d: '%s' is the constructor of its class, which returns nothing: write it without a type.\n",
                     nameTok->line, nameTok->value);
            p->hadError = true;
        }
        size_t ln = strlen(cls) + 1 + strlen(nameTok->value) + 1;
        char *m = (char*)malloc(ln);
        if (m) {
            snprintf(m, ln, "%s.%s", cls, nameTok->value);
            free(nameTok->value);
            nameTok->value = m;
            nameTok->length = strlen(m); // keep token length in sync with new name
        }
    }

    AST *genericParams = NULL;
    bool genericFramePushed = false;
    if (p->current.type == REA_TOKEN_LESS) {
        genericFramePushed = true;
        pushGenericFrame(p);
        reaAdvance(p); // consume '<'
        genericParams = parseGenericParameterList(p);
        if (!genericParams) {
            popGenericFrame(p);
            p->currentFunctionType = prevType;
            p->functionDepth = prevDepth;
            return NULL;
        }
    }

    // Parse parameter list
    if (!reaExpect(p, REA_TOKEN_LEFT_PAREN, "'(' and the parameters of the function")) {
        if (genericFramePushed) popGenericFrame(p);
        p->currentFunctionType = prevType;
        p->functionDepth = prevDepth;
        return NULL;
    }
    AST *params = newASTNode(AST_COMPOUND, NULL);
    // Inject implicit 'myself' parameter as first parameter when inside a class
    if (cls) {
        Token *ptypeTok = newToken(TOKEN_IDENTIFIER, cls, p->current.line, 0);
        AST *refNode = newASTNode(AST_TYPE_REFERENCE, ptypeTok);
        setTypeAST(refNode, TYPE_RECORD);
        AST *ptrNode = newASTNode(AST_POINTER_TYPE, NULL);
        setTypeAST(ptrNode, TYPE_POINTER);
        setRight(ptrNode, refNode);
        Token *selfTok = newToken(TOKEN_IDENTIFIER, "myself", p->current.line, 0);
        AST *selfVar = newASTNode(AST_VARIABLE, selfTok);
        setTypeAST(selfVar, TYPE_POINTER);
        AST *selfDecl = newASTNode(AST_VAR_DECL, NULL);
        addChild(selfDecl, selfVar);
        setRight(selfDecl, ptrNode);
        setTypeAST(selfDecl, TYPE_POINTER);
        addChild(params, selfDecl);
    }
    if (p->current.type == REA_TOKEN_VOID && reaPeekToken(p).type == REA_TOKEN_RIGHT_PAREN) {
        reaAdvance(p); // `f(void)`: no parameters
    }
    int namelessLine = 0; // of the first parameter without a name
    char nameless[192];
    bool wantsParameter = p->current.type != REA_TOKEN_RIGHT_PAREN; // at first, and after each ','
    while (wantsParameter) {
        wantsParameter = false;
        AST *ptypeNode = NULL;
        VarType pvtype = TYPE_VOID;
        if (tokenIsIdentifierLike(p->current.type)) {
            Token *typeRefTok = copyCurrentTokenAsIdentifier(p);
            if (!typeRefTok) break;
            if (isGenericTypeParam(p, typeRefTok->value)) {
                AST *refNode = newASTNode(AST_TYPE_REFERENCE, typeRefTok);
                setTypeAST(refNode, TYPE_UNKNOWN);
                ptypeNode = refNode;
                pvtype = TYPE_UNKNOWN;
                reaAdvance(p); // consume type identifier
                reaRefuseTypeArguments(p, typeRefTok);
            } else {
                AST *refNode = newASTNode(AST_TYPE_REFERENCE, typeRefTok);
                setTypeAST(refNode, TYPE_RECORD);
                reaAdvance(p); // consume type identifier
                parseTypeArgumentsIfPresent(p, refNode);
                AST *ptrNode = newASTNode(AST_POINTER_TYPE, NULL);
                setTypeAST(ptrNode, TYPE_POINTER);
                setRight(ptrNode, refNode);
                ptypeNode = ptrNode;
                pvtype = TYPE_POINTER;
            }
        } else {
            ReaTokenType paramTypeTok = p->current.type;
            if (!tokenIsTypeKeyword(paramTypeTok) || paramTypeTok == REA_TOKEN_VOID) {
                reaExpected(p, "the type of a parameter");
                break;
            }
            pvtype = mapType(paramTypeTok);
            const char *ptname = typeName(paramTypeTok);
            Token *ptypeTok = newToken(TOKEN_IDENTIFIER, ptname, p->current.line, 0);
            ptypeNode = newASTNode(AST_TYPE_IDENTIFIER, ptypeTok);
            setTypeAST(ptypeNode, pvtype);
            reaAdvance(p); // consume param type
        }

        char wantsParamName[112];
        {
            char after[64];
            reaQuoteToken(&p->previous, after, sizeof(after));
            snprintf(wantsParamName, sizeof(wantsParamName), "the name of a parameter after its type %s", after);
        }
        Token *paramNameTok = NULL;
        if (reaAtName(p)) {
            paramNameTok = copyCurrentTokenAsIdentifier(p);
            reaAdvance(p); // consume param name
        } else if (p->current.type == REA_TOKEN_COMMA || p->current.type == REA_TOKEN_RIGHT_PAREN) {
            // `int f(int, str);`: only a declaration without a body can leave the names out
            char noName[24];
            snprintf(noName, sizeof(noName), "#%d", params->child_count + 1);
            paramNameTok = newToken(TOKEN_IDENTIFIER, noName, p->previous.line, 0);
            if (namelessLine == 0) {
                namelessLine = p->previous.line;
                snprintf(nameless, sizeof(nameless), "expected %s, as the function has a body here", wantsParamName);
            }
        }
        if (!paramNameTok) {
            reaExpected(p, wantsParamName);
            break;
        }
        AST *paramVar = newASTNode(AST_VARIABLE, paramNameTok);

        AST *paramTypeNode = ptypeNode;
        VarType paramVarType = pvtype;
        if (p->current.type == REA_TOKEN_LEFT_BRACKET) {
            paramTypeNode = parseArrayType(p, paramTypeNode, &paramVarType, true);
            if (!paramTypeNode) {
                p->hadError = true;
            }
        }
        setTypeAST(paramVar, paramVarType);

        bool duplicateParam = false;
        for (int pi = 0; pi < params->child_count && !duplicateParam; pi++) {
            AST *existingDecl = params->children[pi];
            if (!existingDecl || existingDecl->type != AST_VAR_DECL) continue;
            for (int pj = 0; pj < existingDecl->child_count; pj++) {
                AST *existingVar = existingDecl->children[pj];
                if (!existingVar || !existingVar->token || !existingVar->token->value) continue;
                if (strcasecmp(existingVar->token->value, paramNameTok->value) == 0) {
                    reaDiagf( "L%d: duplicate parameter '%s' in function declaration.\n",
                            paramNameTok->line, paramNameTok->value);
                    p->hadError = true;
                    duplicateParam = true;
                    break;
                }
            }
        }

        AST *paramDecl = newASTNode(AST_VAR_DECL, NULL);
        addChild(paramDecl, paramVar);
        setRight(paramDecl, paramTypeNode);
        setTypeAST(paramDecl, paramVarType);

        if (p->current.type == REA_TOKEN_EQUAL) {
            reaAdvance(p); // consume '='
            AST *defaultExpr = parseExpression(p);
            if (defaultExpr) setLeft(paramDecl, defaultExpr);
        }

        addChild(params, paramDecl);
        reaNoteName(p, paramNameTok->value, false, NULL);

        if (p->current.type == REA_TOKEN_COMMA) {
            reaAdvance(p);
            wantsParameter = true;
        }
    }
    reaExpect(p, REA_TOKEN_RIGHT_PAREN, "',' or ')' after a parameter");

    if (pointerWrapped && reaExpect(p, REA_TOKEN_RIGHT_PAREN, "another ')', for the function that is returned")) {
        AST *pointerParams = parseFunctionPointerParamTypes(p);
        if (pointerParams) {
            typeNode = buildProcPointerType(typeNode, pointerParams);
            vtype = TYPE_POINTER;
        }
    }

    if (p->current.type == REA_TOKEN_LEFT_BRACKET) {
        typeNode = parseArrayType(p, typeNode, &vtype, true);
    }

    // Parse function body. Previously the parser split variable declarations
    // from executable statements and wrapped them into an `AST_BLOCK` with two
    // children (declarations and statements).  This caused any variable
    // initializer with side effects—such as `spawn worker()`—to be emitted
    // before preceding statements when compiled, leading to confusing behavior
    // and runtime errors.  Instead, parse the body as a simple compound block
    // preserving the original statement order so initializers execute where
    // they appear in source.
    HashTable *outer_proc_table = current_procedure_table;
    HashTable *local_proc_table = NULL;
    AST *block = NULL;
    bool has_body = false;
    if (p->current.type == REA_TOKEN_LEFT_BRACE && namelessLine > 0) reaGiveUp(p, namelessLine, nameless);
    if (p->current.type == REA_TOKEN_LEFT_BRACE) {
        local_proc_table = pushProcedureTable();
        block = parseBlock(p);  // consumes braces and returns AST_COMPOUND
        has_body = true;
        if (local_proc_table) {
            popProcedureTable(false);
        }
        if (block && vtype != TYPE_VOID && !g_reaGaveUp && !p->hadError && strcasecmp(nameTok->value, "main") != 0 &&
            !reaMakes(nameTok->value) && !reaMayReturn(block)) {
            const char *own = strpbrk(nameTok->value, ".$");
            reaDiagf("L%d: '%s' has a result, and no 'return' gives it one.\n", nameTok->line, own ? own + 1 : nameTok->value);
            p->hadError = true;
        }
    } else if (!g_reaGaveUp) {
        // `int f(int x);`, whose body comes later
        char what[MAX_SYMBOL_LENGTH + 64];
        snprintf(what, sizeof(what), "'{' and the body of '%s'", nameTok->value ? nameTok->value : "");
        reaExpect(p, REA_TOKEN_SEMICOLON, what);
    }

    AST *func = (vtype == TYPE_VOID) ? newASTNode(AST_PROCEDURE_DECL, nameTok)
                                     : newASTNode(AST_FUNCTION_DECL, nameTok);
    // A method without a body has code all the same, which does nothing: the classes that extend its own give it one.
    func->is_forward_decl = !has_body && !cls;
    if (methodIndex >= 0) {
        func->is_virtual = true;
        func->i_val = methodIndex;
    }
    if (params->child_count > 0) {
        func->children = params->children;
        func->child_count = params->child_count;
        func->child_capacity = params->child_capacity;
        astTakeDepth(func, params);
        for (int i = 0; i < func->child_count; i++) {
            if (func->children[i]) func->children[i]->parent = func;
        }
        params->children = NULL;
        params->child_count = 0;
        params->child_capacity = 0;
    }
    freeAST(params);
    if (vtype == TYPE_VOID) {
        // Procedures carry body in right; no return type node
        setRight(func, block);
    } else {
        setRight(func, typeNode);
        setExtra(func, block);
    }
    if (genericParams) {
        setLeft(func, genericParams);
    }
    if (genericFramePushed) {
        popGenericFrame(p);
    }

    if (local_proc_table) {
        func->symbol_table = (Symbol*)local_proc_table;
    }
    setTypeAST(func, vtype);
    

    

    // Register function in procedure table (reuse existing entry for forward declarations)
    char lower_name[MAX_SYMBOL_LENGTH];
    strncpy(lower_name, nameTok->value, sizeof(lower_name) - 1);
    lower_name[sizeof(lower_name) - 1] = '\0';
    for (int i = 0; lower_name[i]; i++) lower_name[i] = (char)tolower((unsigned char)lower_name[i]);

    HashTable *target_table = outer_proc_table ? outer_proc_table : procedure_table;
    if (!target_table) {
        target_table = reaEnsureProcedureTable();
    }

    char symbol_lookup_name[MAX_SYMBOL_LENGTH * 2 + 2];
    if (target_table == procedure_table && p->inModule && p->currentModuleName && *p->currentModuleName) {
        snprintf(symbol_lookup_name, sizeof(symbol_lookup_name), "%s.%s", p->currentModuleName, lower_name);
        symbol_lookup_name[sizeof(symbol_lookup_name) - 1] = '\0';
        toLowerString(symbol_lookup_name);
    } else {
        strncpy(symbol_lookup_name, lower_name, sizeof(symbol_lookup_name) - 1);
        symbol_lookup_name[sizeof(symbol_lookup_name) - 1] = '\0';
    }

    /* A `#import`ed/`use`d dependency file is parsed via its own, independent
     * reaFrontendParseSource() call (loadModuleRecursive), long after the
     * program's own entry file was already fully parsed and registered its
     * own top-level `main`. Without this guard, a dependency file's stray
     * top-level `main` (declared for the file's own standalone testing,
     * outside any `module { }` block) reuses-and-overwrites the entry file's
     * already-registered bare "main" symbol below, silently making the
     * dependency's main the program's entry point instead. Only `main` is
     * special-cased here (matching the language's contract that only the
     * entry file's own main is ever the program entry point); other
     * top-level dependency-file symbols are unaffected. */
    bool suppress_registration = !p->inModule && !p->currentClassName &&
                                  target_table == procedure_table &&
                                  reaFrontendIsParsingLibraryFile() &&
                                  strcasecmp(lower_name, "main") == 0;

    Symbol *sym = (!suppress_registration && target_table)
                      ? hashTableLookup(target_table, symbol_lookup_name)
                      : NULL;
    if (sym && sym->is_alias && sym->real_symbol) {
        /* The bare name is a shared namespace: a class publishes its constructor
         * under the plain class name (the alias built at the bottom of this
         * function), and Rea identifiers are case-insensitive, so a free
         * `void widget(...)` looks up the very entry `class Widget`'s constructor
         * was published under. Adopting it would then overwrite the constructor's
         * type/type_def/arity with this function's signature -- which is how a
         * VOID constructor came to be recorded as returning Int, leaving the VM
         * to pop a bogus "return value" off the stack after `new Widget(5)`
         * ("Cannot assign INTEGER to POINTER for symbol 'w'").
         *
         * A free function is never a constructor, so take a symbol of our own and
         * leave the constructor's alone; `new` still reaches it by its dotted
         * `Class.Class` name (resolveConstructorCallName, pscal-core compiler.c).
         * The constructor's own declaration arrives dotted and is unaffected. */
        if (reaAliasTargetIsConstructor(sym, symbol_lookup_name)) {
            sym = NULL;
        } else {
            sym = sym->real_symbol;
        }
    }

    bool sym_is_new = false;
    if (!suppress_registration && !sym) {
        sym = (Symbol*)calloc(1, sizeof(Symbol));
        if (sym) {
            sym->name = strdup(symbol_lookup_name);
            sym_is_new = true;
            if (target_table) {
                hashTableInsert(target_table, sym);
            }
        }
    }
    // `int f(int x);` behind the function itself says nothing new
    AST *known = sym && !sym_is_new ? sym->type_def : NULL;
    bool said = !has_body && known && (known->type == AST_FUNCTION_DECL ? known->extra : known->right) != NULL;
    if (sym && !said) {
        sym->type = vtype;
        if (sym->type_def) {
            freeAST(sym->type_def);
        }
        sym->type_def = copyAST(func);
        if (!has_body) {
            sym->is_defined = false;
        }
        /* Compute arity from the just-parsed parameter list now, rather than
         * leaving it at the calloc'd 0 until this function's own body is
         * compiled. Without this, a call site compiled earlier (e.g. an
         * earlier top-level function calling one declared later) reads a
         * stale arity of 0 off this stub and reports a bogus arity-mismatch
         * error before the real definition is ever reached. */
        int computed_arity = 0;
        for (int i = 0; i < func->child_count; i++) {
            AST *paramGroup = func->children[i];
            if (!paramGroup || paramGroup->type != AST_VAR_DECL) continue;
            int groupCount = paramGroup->child_count > 0 ? paramGroup->child_count : 1;
            computed_arity += groupCount;
        }
        if (computed_arity > 255) computed_arity = 255;
        if (computed_arity < 0) computed_arity = 0;
        sym->arity = (uint8_t)computed_arity;
    }

    // A method has no name but `Class.method`: under its bare name it took the place of a function or a built-in
    // routine that is called the same.
    // If this is a constructor (method name equals class name), add alias 'ClassName' -> real symbol
    if (cls && sym_is_new && nameTok && nameTok->value) {
        const char* dot = strchr(nameTok->value, '.');
        if (dot) {
            size_t cls_len = (size_t)(dot - nameTok->value);
            if (strlen(cls) == cls_len && strncasecmp(nameTok->value, cls, cls_len) == 0) {
                const char* after = dot + 1;
                if (strncasecmp(after, cls, cls_len) == 0 && after[cls_len] == '\0' &&
                    !reaNameHeldByRoutine(target_table, cls)) {
                    Symbol* alias = (Symbol*)calloc(1, sizeof(Symbol));
                    if (alias) {
                        alias->name = strdup(cls);
                        if (alias->name) {
                            for (int i = 0; alias->name[i]; i++) alias->name[i] = (char)tolower((unsigned char)alias->name[i]);
                        }
                        alias->is_alias = true;
                        alias->real_symbol = sym;
                        alias->type = vtype;
                        alias->type_def = sym ? copyAST(sym->type_def) : NULL;
                        if (target_table) {
                            hashTableInsert(target_table, alias);
                        } else {
                            if (alias->type_def) {
                                freeAST(alias->type_def);
                            }
                            free(alias->name);
                            free(alias);
                        }
                    }
                }
            }
        }
    }

    p->currentFunctionType = prevType;
    p->functionDepth = prevDepth;
    reaCloseNames(p, names);
    return func;
}

static AST *parseBlock(ReaParser *p) {
    int from = p->current.line;
    if (!reaExpect(p, REA_TOKEN_LEFT_BRACE, "'{'")) return NULL;
    AST *block = newASTNode(AST_COMPOUND, NULL);
    int names = reaOpenNames(p);
    while (p->current.type != REA_TOKEN_RIGHT_BRACE && p->current.type != REA_TOKEN_EOF) {
        if (p->current.type == REA_TOKEN_SEMICOLON) {
            reaAdvance(p); // an empty statement
            continue;
        }
        AST *stmt = parseStatement(p);
        if (!stmt) break;
        addChild(block, stmt);
    }
    reaCloseNames(p, names);
    reaExpectClosingBrace(p, "block", from);
    return block;
}

/* A call of a built-in routine that programs do not see. */
static AST *reaCall(const char *name, int line) {
    AST *call = newASTNode(AST_PROCEDURE_CALL, newToken(TOKEN_IDENTIFIER, name, line, 0));
    setTypeAST(call, strcmp(name, "__pas_try_enter") == 0 || strcmp(name, "__rea_caught") == 0 ? TYPE_BOOLEAN
                     : strncmp(name, "__rea_index", 11) == 0                                   ? TYPE_INT64
                     : strcmp(name, "__rea_thrown") == 0                                       ? TYPE_UNKNOWN : TYPE_VOID);
    return call;
}

static AST *parseReturn(ReaParser *p) {
    ReaToken ret = p->current;
    reaAdvance(p); // consume 'return'
    AST *value = NULL;
    if (p->current.type != REA_TOKEN_SEMICOLON && p->current.type != REA_TOKEN_RIGHT_BRACE) {
        value = parseExpression(p);
        if (!value) return NULL;
        if (p->currentFunctionType == TYPE_VOID && p->functionDepth > 0) {
            reaGiveUp(p, ret.line, "this function returns nothing, so 'return' takes no value here");
            return NULL;
        }
    } else if (p->currentFunctionType != TYPE_VOID) {
        reaGiveUp(p, ret.line, "return requires a value");
        return NULL;
    }
    if (!reaExpect(p, REA_TOKEN_SEMICOLON, value ? "';' after the value of 'return'" : "';' after 'return'")) return NULL;
    Token *retTok = newToken(TOKEN_RETURN, "return", ret.line, 0);
    AST *node = newASTNode(AST_RETURN, retTok);
    setLeft(node, value);
    if (value) setTypeAST(node, value->var_type); else setTypeAST(node, TYPE_VOID);
    for (int i = 0; i < p->tries; i++) addChild(node, reaCall("__pas_try_leave", ret.line));
    return node;
}

/* `break;` and `continue;` */
static AST *parseBreak(ReaParser *p) {
    bool isBreak = p->current.type == REA_TOKEN_BREAK;
    int line = p->current.line;
    reaAdvance(p);
    if (!reaExpect(p, REA_TOKEN_SEMICOLON, isBreak ? "';' after 'break'" : "';' after 'continue'")) return NULL;
    AST *leaves = isBreak ? newASTNode(AST_BREAK, newToken(TOKEN_BREAK, "break", line, 0))
                          : newASTNode(AST_CONTINUE, newToken(TOKEN_CONTINUE, "continue", line, 0));
    int tries = p->tries - (isBreak ? p->breakTries : p->loopTries);
    if (tries <= 0) return leaves;
    AST *all = newASTNode(AST_COMPOUND, NULL);
    for (int i = 0; i < tries; i++) addChild(all, reaCall("__pas_try_leave", line));
    addChild(all, leaves);
    return all;
}

static AST *parseJoin(ReaParser *p) {
    reaAdvance(p); // consume 'join'
    AST *expr = parseExpression(p);
    if (!expr || !reaExpect(p, REA_TOKEN_SEMICOLON, "';' after the thread of 'join'")) return NULL;
    return newThreadJoin(expr);
}

/* What stands in parentheses after `if`, `while` and `switch`; NULL after an error. */
static AST *parseInParentheses(ReaParser *p, const char *keyword) {
    char what[48];
    snprintf(what, sizeof(what), "'(' after '%s'", keyword);
    if (!reaExpect(p, REA_TOKEN_LEFT_PAREN, what)) return NULL;
    AST *value = parseExpression(p);
    if (!value) return NULL;
    snprintf(what, sizeof(what), "')' after the %s of '%s'", strcmp(keyword, "switch") == 0 ? "value" : "condition", keyword);
    return reaExpect(p, REA_TOKEN_RIGHT_PAREN, what) ? value : NULL;
}

static AST *parseIf(ReaParser *p) {
    reaAdvance(p); // consume 'if'
    AST *condition = parseInParentheses(p, "if");
    AST *thenBranch = condition ? parseStatement(p) : NULL;
    if (!thenBranch) return NULL;
    AST *elseBranch = NULL;
    if (p->current.type == REA_TOKEN_ELSE) {
        reaAdvance(p);
        elseBranch = parseStatement(p);
        if (!elseBranch) return NULL;
    }

    AST *node = newASTNode(AST_IF, NULL);
    setLeft(node, condition);
    setRight(node, thenBranch);
    setExtra(node, elseBranch);
    return node;
}

static AST *parseWhile(ReaParser *p) {
    reaAdvance(p); // consume 'while'
    AST *condition = parseInParentheses(p, "while");
    AST *body = condition ? parseStatement(p) : NULL;
    if (!body) return NULL;

    AST *node = newASTNode(AST_WHILE, NULL);
    setLeft(node, condition);
    setRight(node, body);
    return node;
}

static AST *parseDoWhile(ReaParser *p) {
    reaAdvance(p); // consume 'do'
    AST *body = parseStatement(p);
    if (!body || !reaExpect(p, REA_TOKEN_WHILE, "'while' and a condition after what 'do' repeats")) return NULL;
    AST *cond = parseInParentheses(p, "while");
    if (!cond || !reaExpect(p, REA_TOKEN_SEMICOLON, "';' after the condition of 'do'")) return NULL;
    // Translate do { body } while (cond);  ==>  REPEAT body UNTIL !cond
    Token *notTok = newToken(TOKEN_NOT, "!", cond->token ? cond->token->line : 0, 0);
    AST *notCond = newASTNode(AST_UNARY_OP, notTok);
    setLeft(notCond, cond);
    setTypeAST(notCond, TYPE_BOOLEAN);
    AST *node = newASTNode(AST_REPEAT, NULL);
    setLeft(node, body);
    setRight(node, notCond);
    return node;
}

/* `for (str name : names)`, or `for (name : names)` with a variable that is there already. */
static bool reaAtForEach(ReaParser *p) {
    if (!tokenIsNameToken(p->current.type)) return false;
    ReaLexer ahead = p->lexer;
    ReaToken token = reaNextToken(&ahead);
    if (token.type == REA_TOKEN_COLON) return true;
    if (!tokenIsNameToken(token.type)) return false;
    token = reaNextToken(&ahead);
    while (token.type == REA_TOKEN_LEFT_BRACKET) {
        do {
            token = reaNextToken(&ahead);
        } while (token.type == REA_TOKEN_NUMBER || tokenIsNameToken(token.type));
        if (token.type != REA_TOKEN_RIGHT_BRACKET) return false;
        token = reaNextToken(&ahead);
    }
    return token.type == REA_TOKEN_COLON;
}

static AST *reaVariable(const char *name, VarType type, int line) {
    AST *variable = newASTNode(AST_VARIABLE, newToken(TOKEN_IDENTIFIER, name, line, 0));
    setTypeAST(variable, type);
    return variable;
}

/* Declares a variable with the value `value`. Without `type` it gets the type of the value. */
static AST *reaDeclare(const char *name, AST *type, AST *value, int line) {
    AST *decl = newASTNode(AST_VAR_DECL, NULL);
    addChild(decl, reaVariable(name, type ? type->var_type : TYPE_UNKNOWN, line));
    setLeft(decl, value);
    if (type) setRight(decl, type);
    setTypeAST(decl, type ? type->var_type : TYPE_UNKNOWN);
    return decl;
}

static AST *reaInt64(int line) {
    AST *type = newASTNode(AST_TYPE_IDENTIFIER, newToken(TOKEN_IDENTIFIER, "int64", line, 0));
    setTypeAST(type, TYPE_INT64);
    return type;
}

/* What the loop goes through is worked out once, before it, and copied: the body may change the original.
 *
 *     { list = names; at = first(list); last = last(list); while (at <= last) { { str name = list[at]; body } at += 1; } }
 */
static AST *parseForEach(ReaParser *p) {
    int line = p->current.line;
    AST *type = NULL;
    VarType kind = TYPE_UNKNOWN;
    if (reaPeekToken(p).type != REA_TOKEN_COLON) {
        type = parsePointerParamType(p);
        if (!type) return NULL;
        kind = type->var_type;
    }
    Token *name = copyCurrentTokenAsIdentifier(p);
    if (!name) return NULL;
    reaAdvance(p);
    if (type && p->current.type == REA_TOKEN_LEFT_BRACKET) type = parseArrayType(p, type, &kind, true);
    if (!reaExpect(p, REA_TOKEN_COLON, "':' after the variable of 'for'")) return NULL;
    AST *through = parseExpression(p);
    if (!through || !reaExpect(p, REA_TOKEN_RIGHT_PAREN, "')' after what 'for' goes through")) return NULL;

    char list[48], at[48], last[48];
    int number = p->forEachCount++;
    snprintf(list, sizeof(list), "__rea_list_%d", number);
    snprintf(at, sizeof(at), "__rea_at_%d", number);
    snprintf(last, sizeof(last), "__rea_last_%d", number);

    AST *element = newASTNode(AST_ARRAY_ACCESS, NULL);
    setLeft(element, reaVariable(list, TYPE_UNKNOWN, line));
    addChild(element, reaVariable(at, TYPE_INT64, line));
    setTypeAST(element, TYPE_UNKNOWN);
    AST *take;
    if (type) {
        take = reaDeclare(name->value, type, element, line);
        reaNoteName(p, name->value, false, NULL);
    } else {
        AST *assign = newASTNode(AST_ASSIGN, newToken(TOKEN_ASSIGN, "=", line, 0));
        setLeft(assign, reaVariable(name->value, TYPE_UNKNOWN, line));
        setRight(assign, element);
        take = newASTNode(AST_EXPR_STMT, assign->token);
        setLeft(take, assign);
    }
    freeToken(name);
    AST *body = parseStatement(p);
    if (!body) return NULL;

    AST *one = newASTNode(AST_NUMBER, newToken(TOKEN_INTEGER_CONST, "1", line, 0));
    setTypeAST(one, TYPE_INT64);
    one->i_val = 1;
    AST *step = newASTNode(AST_ASSIGN, newToken(TOKEN_PLUS, "+", line, 0));
    setLeft(step, reaVariable(at, TYPE_INT64, line));
    setRight(step, one);
    setTypeAST(step, TYPE_INT64);
    AST *post = newASTNode(AST_EXPR_STMT, step->token);
    setLeft(post, step);

    AST *round = newASTNode(AST_COMPOUND, NULL);
    addChild(round, take);
    addChild(round, body);
    AST *rounds = newASTNode(AST_COMPOUND, NULL);
    addChild(rounds, rewriteContinueWithPost(round, post));
    addChild(rounds, post);
    AST *more = newASTNode(AST_BINARY_OP, newToken(TOKEN_LESS_EQUAL, "<=", line, 0));
    setLeft(more, reaVariable(at, TYPE_INT64, line));
    setRight(more, reaVariable(last, TYPE_INT64, line));
    setTypeAST(more, TYPE_BOOLEAN);
    AST *loop = newASTNode(AST_WHILE, NULL);
    setLeft(loop, more);
    setRight(loop, rounds);

    AST *first = reaCall("__rea_index_first", line), *end = reaCall("__rea_index_last", line);
    addChild(first, reaVariable(list, TYPE_UNKNOWN, line));
    addChild(end, reaVariable(list, TYPE_UNKNOWN, line));
    AST *whole = newASTNode(AST_COMPOUND, NULL);
    addChild(whole, reaDeclare(list, NULL, through, line));
    addChild(whole, reaDeclare(at, reaInt64(line), first, line));
    addChild(whole, reaDeclare(last, reaInt64(line), end, line));
    addChild(whole, loop);
    return whole;
}

static AST *parseFor(ReaParser *p) {
    reaAdvance(p); // consume 'for'
    if (!reaExpect(p, REA_TOKEN_LEFT_PAREN, "'(' after 'for'")) return NULL;

    // What comes first, if anything: a declaration or an expression
    int names = reaOpenNames(p);
    if (reaAtForEach(p)) {
        AST *loop = parseForEach(p);
        reaCloseNames(p, names);
        return loop;
    }
    AST *init = NULL;
    if (p->current.type == REA_TOKEN_SEMICOLON) {
        reaAdvance(p);
    } else if (reaAtDeclaration(p)) {
        int line = p->current.line;
        init = parseVarDecl(p); // and its ';'
        if (!init) return NULL;
        if (init->type == AST_FUNCTION_DECL || init->type == AST_PROCEDURE_DECL) {
            reaGiveUp(p, line, "a function cannot be declared in the parentheses of 'for'");
            return NULL;
        }
    } else {
        AST *expr = parseExpressionStatement(p);
        if (!expr || !reaExpect(p, REA_TOKEN_SEMICOLON, "';' after the first part of 'for'")) return NULL;
        init = newASTNode(AST_EXPR_STMT, expr->token);
        setLeft(init, expr);
    }

    // The condition; without one the loop has no end of its own
    AST *cond = NULL;
    if (p->current.type != REA_TOKEN_SEMICOLON) {
        cond = parseExpression(p);
        if (!cond) return NULL;
    } else {
        Token *tt = newToken(TOKEN_TRUE, "true", p->current.line, 0);
        cond = newASTNode(AST_BOOLEAN, tt);
        cond->i_val = 1;
        setTypeAST(cond, TYPE_BOOLEAN);
    }
    if (!reaExpect(p, REA_TOKEN_SEMICOLON, "';' after the condition of 'for'")) return NULL;

    // What follows each round, if anything
    AST *post = NULL;
    if (p->current.type != REA_TOKEN_RIGHT_PAREN) {
        AST *expr = parseExpressionStatement(p);
        if (!expr) return NULL;
        post = newASTNode(AST_EXPR_STMT, expr->token);
        setLeft(post, expr);
    }
    if (!reaExpect(p, REA_TOKEN_RIGHT_PAREN, "')' after the last part of 'for'")) return NULL;

    AST *body = parseStatement(p);
    if (!body) return NULL;
    reaCloseNames(p, names);

    if (post) {
        body = rewriteContinueWithPost(body, post);
    }

    AST *whileBody = NULL;
    if (post) {
        whileBody = newASTNode(AST_COMPOUND, NULL);
        addChild(whileBody, body);
        addChild(whileBody, post);
    } else {
        whileBody = body;
    }
    AST *whileNode = newASTNode(AST_WHILE, NULL);
    setLeft(whileNode, cond);
    setRight(whileNode, whileBody);

    if (init) {
        AST *outer = newASTNode(AST_COMPOUND, NULL);
        addChild(outer, init);
        addChild(outer, whileNode);
        return outer;
    } else {
        return whileNode;
    }
}

/* The end of a switch or a match, behind its last case. */
static bool reaExpectEndOfCases(ReaParser *p, const char *of, int from) {
    if (p->current.type != REA_TOKEN_RIGHT_BRACE && p->current.type != REA_TOKEN_EOF) {
        char what[64];
        snprintf(what, sizeof(what), "'case', 'default' or '}' in the %s", of);
        reaReportExpected(p, what, true);
        return false;
    }
    return reaExpectClosingBrace(p, of, from);
}

/* C's switch to the compiler, so that a `break` leaves it from any depth and a `continue` goes to the
 * loop around it. But a case doesn't run on into the next: a `break` is put at the end of each. Only
 * labels that follow one another share what comes then, `case 1: case 2:` as `case 1, 2:` does. */
static AST *parseSwitch(ReaParser *p) {
    reaAdvance(p); // consume 'switch'
    AST *expr = parseInParentheses(p, "switch");
    if (!expr) return NULL;
    int from = p->current.line;
    if (!reaExpect(p, REA_TOKEN_LEFT_BRACE, "'{' and the cases of 'switch'")) return NULL;
    AST *node = newASTNode(AST_CASE, NULL);
    node->i_val = AST_CASE_C_SWITCH;
    setLeft(node, expr);
    bool sawDefault = false;
    while (p->current.type == REA_TOKEN_CASE || p->current.type == REA_TOKEN_DEFAULT) {
        AST *branch = NULL; // that of the last label, whose body the others run on into
        int line = p->current.line;
        bool isDefault = p->current.type == REA_TOKEN_DEFAULT;
        reaAdvance(p);
        if (isDefault) {
            if (sawDefault) {
                reaGiveUp(p, line, "this switch has a 'default' already");
                return node;
            }
            sawDefault = true;
            branch = newASTNode(AST_CASE_BRANCH, NULL);
            addChild(node, branch);
        } else {
            for (;;) {
                AST *label = parseExpression(p);
                if (!label) return node;
                branch = newASTNode(AST_CASE_BRANCH, NULL);
                setLeft(branch, label);
                addChild(node, branch);
                if (p->current.type != REA_TOKEN_COMMA) break;
                reaAdvance(p);
            }
        }
        if (!reaExpect(p, REA_TOKEN_COLON, isDefault ? "':' after 'default'" : "',' or ':' after the value of 'case'")) {
            return node;
        }
        AST *body = newASTNode(AST_COMPOUND, NULL);
        setRight(branch, body);
        int names = reaOpenNames(p);
        while (p->current.type != REA_TOKEN_CASE && p->current.type != REA_TOKEN_DEFAULT &&
               p->current.type != REA_TOKEN_RIGHT_BRACE && p->current.type != REA_TOKEN_EOF) {
            AST *stmt = parseStatement(p);
            if (!stmt) return node;
            addChild(body, stmt);
        }
        reaCloseNames(p, names);
        if (body->child_count > 0 && body->children[body->child_count - 1]->type != AST_BREAK) {
            addChild(body, newASTNode(AST_BREAK, newToken(TOKEN_BREAK, "break", p->previous.line, 0)));
        }
    }
    reaExpectEndOfCases(p, "switch", from);
    return node;
}

static AST *ensureCompound(AST *node) {
    if (!node) return NULL;
    if (node->type == AST_COMPOUND) {
        return node;
    }
    AST *block = newASTNode(AST_COMPOUND, NULL);
    addChild(block, node);
    return block;
}

/* A name, which the case gives to the value, or a value to compare it with: `case (n)` compares, too. */
static AST *parseMatchPattern(ReaParser *p) {
    if (tokenIsIdentifierLike(p->current.type) &&
        (reaPeekToken(p).type == REA_TOKEN_ARROW || reaPeekToken(p).type == REA_TOKEN_IF)) {
        AST *binding = newASTNode(AST_PATTERN_BINDING, copyCurrentTokenAsIdentifier(p));
        reaAdvance(p);
        return binding;
    }
    return parseExpression(p);
}

static AST *parseMatchCase(ReaParser *p) {
    reaAdvance(p); // consume 'case'
    AST *pattern = parseMatchPattern(p);
    if (!pattern) return NULL;
    int names = reaOpenNames(p);
    if (pattern->type == AST_PATTERN_BINDING) {
        Value value;
        if (reaMeaning(p, pattern->token->value, &value) != REA_NAME_CONSTANT) {
            reaNoteName(p, pattern->token->value, false, NULL);
        }
        freeValue(&value);
    }
    AST *guard = NULL;
    if (p->current.type == REA_TOKEN_IF) {
        reaAdvance(p);
        guard = parseExpression(p);
        if (!guard) return NULL;
    }
    if (!reaExpect(p, REA_TOKEN_ARROW, guard ? "'->' after the condition of the case" : "'->' after the pattern")) return NULL;
    AST *body = parseStatement(p);
    if (!body) return NULL;
    reaCloseNames(p, names);
    AST *branch = newASTNode(AST_MATCH_BRANCH, NULL);
    setLeft(branch, pattern);
    setExtra(branch, guard);
    setRight(branch, ensureCompound(body));
    return branch;
}

static AST *parseMatch(ReaParser *p) {
    Token *keyword = newToken(TOKEN_IDENTIFIER, "match", p->current.line, 0);
    reaAdvance(p); // consume 'match'
    AST *expr = parseExpression(p);
    if (!expr) return NULL;
    int from = p->current.line;
    if (!reaExpect(p, REA_TOKEN_LEFT_BRACE, "'{' and the cases of 'match'")) return NULL;
    AST *node = newASTNode(AST_MATCH, keyword);
    setLeft(node, expr);
    bool sawDefault = false;
    while (p->current.type == REA_TOKEN_CASE || p->current.type == REA_TOKEN_DEFAULT) {
        if (p->current.type == REA_TOKEN_CASE) {
            AST *branch = parseMatchCase(p);
            if (!branch) return node;
            addChild(node, branch);
            continue;
        }
        if (sawDefault) {
            reaGiveUp(p, p->current.line, "multiple default branches in match statement");
            return node;
        }
        reaAdvance(p); // consume 'default'
        AST *body = reaExpect(p, REA_TOKEN_ARROW, "'->' after 'default'") ? parseStatement(p) : NULL;
        if (!body) return node;
        setExtra(node, ensureCompound(body));
        sawDefault = true;
    }
    reaExpectEndOfCases(p, "match", from);
    return node;
}

/* `throw value;`: the semantic pass adds what the value is, once its type is known. */
static AST *parseThrow(ReaParser *p) {
    int line = p->current.line;
    reaAdvance(p); // consume 'throw'
    if (p->current.type == REA_TOKEN_SEMICOLON) {
        reaGiveUp(p, line, "'throw' needs a value, as in 'throw \"no such file\";'");
        return NULL;
    }
    AST *value = parseExpression(p);
    if (!value || !reaExpect(p, REA_TOKEN_SEMICOLON, "';' after the value of 'throw'")) return NULL;
    AST *call = reaCall("__rea_throw", line);
    addChild(call, value);
    return call;
}

/* `try { } catch (Late e) { } catch (str e) { }`. The core has the try records (vmPascalTryEnter): __pas_try_enter()
 * is true at first, and gives false when something thrown comes back to it.
 *
 *     if (__pas_try_enter()) { block; __pas_try_leave(); }
 *     else { __pas_try_leave(); if (__rea_caught(kind)) { Late e = __rea_thrown(); ... } else ... else __rea_rethrow(); }
 */
static AST *parseTry(ReaParser *p) {
    int line = p->current.line;
    reaAdvance(p); // consume 'try'
    if (p->current.type != REA_TOKEN_LEFT_BRACE) {
        reaExpected(p, "'{' after 'try'");
        return NULL;
    }
    p->tries++;
    AST *block = parseBlock(p);
    p->tries--;
    if (!block) return NULL;
    if (p->current.type != REA_TOKEN_CATCH) {
        reaExpected(p, "'catch' after the block of 'try'");
        return block;
    }
    AST *otherwise = newASTNode(AST_COMPOUND, NULL);
    addChild(otherwise, reaCall("__pas_try_leave", line));
    AST *before = NULL; // the `if` of the catch above
    while (p->current.type == REA_TOKEN_CATCH) {
        int at = p->current.line;
        reaAdvance(p);
        if (!reaExpect(p, REA_TOKEN_LEFT_PAREN, "'(' after 'catch'")) return block;
        AST *type = parsePointerParamType(p);
        if (!type) return block;
        Token *name = tokenIsIdentifierLike(p->current.type) ? copyCurrentTokenAsIdentifier(p) : NULL;
        if (!name) {
            reaExpected(p, "a name for what is caught, after its type");
            return block;
        }
        reaAdvance(p);
        if (!reaExpect(p, REA_TOKEN_RIGHT_PAREN, "')' after the name in 'catch'")) return block;
        int names = reaOpenNames(p);
        reaNoteName(p, name->value, false, NULL);
        AST *body = parseStatement(p);
        reaCloseNames(p, names);
        if (!body) return block;
        AST *handler = newASTNode(AST_COMPOUND, NULL);
        addChild(handler, reaDeclare(name->value, type, reaCall("__rea_thrown", at), at));
        addChild(handler, ensureCompound(body));
        freeToken(name);
        AST *caught = newASTNode(AST_IF, NULL);
        setLeft(caught, reaCall("__rea_caught", at));
        setRight(caught, handler);
        if (before) setExtra(before, caught);
        else addChild(otherwise, caught);
        before = caught;
    }
    if (p->current.length == 7 && strncmp(p->current.start, "finally", 7) == 0 && reaPeekToken(p).type == REA_TOKEN_LEFT_BRACE) {
        reaGiveUp(p, p->current.line, "Rea has no 'finally': write what comes last after the 'try', and in each 'catch' that leaves");
        return block;
    }
    setExtra(before, reaCall("__rea_rethrow", line));
    addChild(block, reaCall("__pas_try_leave", line));
    AST *whole = newASTNode(AST_IF, NULL);
    setLeft(whole, reaCall("__pas_try_enter", line));
    setRight(whole, block);
    setExtra(whole, otherwise);
    return whole;
}

/* The declaration of a constant that was read, whose value the parser itself works out if it can. */
static AST *reaConstant(ReaParser *p, Token *nameTok, AST *typeNode, VarType vtype, AST *value) {
    AST *node = newASTNode(AST_CONST_DECL, nameTok);
    setLeft(node, value);
    if (typeNode) setRight(node, typeNode);
    Value v = makeVoid();
    if (vtype == TYPE_ARRAY) {
        // The declared array type wins; the literal is materialised by the
        // compiler's CONST_DECL path rather than as a scalar compiler constant.
        setTypeAST(node, TYPE_ARRAY);
        if (p->currentClassName && p->functionDepth == 0) {
            reaGiveUp(p, nameTok->line, "a class cannot have an array as a constant: declare it outside the class");
        }
    } else {
        setTypeAST(node, value->var_type);
        ReaNameKind kind = REA_NAME_CONSTANT;
        const Token *name = NULL;
        // The program's own are known to the compiler, by name; any other is replaced by its value
        bool inner = p->innerScopes > 0;
        if (!inner || reaFillInConstants(p, value, &kind, &name)) v = evaluateConstantDeclaration(value, vtype);
        if (kind == REA_NAME_VARIABLE) {
            reaDiagf("L%d: the value of a constant must be a constant, and '%s' is a variable.\n", nameTok->line,
                     name->value);
            p->hadError = true;
        } else if (isIntlikeType(vtype) && isRealType(VALUE_TYPE(v))) {
            reaDiagf("L%d: Integer constant '%s' cannot have a real value.\n", nameTok->line, nameTok->value);
            p->hadError = true;
        } else if (VALUE_TYPE(v) != TYPE_VOID && VALUE_TYPE(v) != TYPE_UNKNOWN) {
            if (inner) becomeLiteral(value, &v);
            else addCompilerConstant(nameTok->value, &v, nameTok->line);
            if (!typeNode) setTypeAST(node, VALUE_TYPE(v));
        }
    }
    reaNoteName(p, nameTok->value, true, &v);
    freeValue(&v);
    return node;
}

static AST *parseConstDecl(ReaParser *p) {
    reaAdvance(p); // consume 'const'
    AST *typeNode = NULL;
    VarType vtype = TYPE_UNKNOWN;
    if (tokenIsTypeKeyword(p->current.type) && p->current.type != REA_TOKEN_VOID) {
        ReaTokenType typeTok = p->current.type;
        vtype = mapType(typeTok);
        const char *tname = typeName(typeTok);
        Token *ttok = newToken(TOKEN_IDENTIFIER, tname, p->current.line, 0);
        typeNode = newASTNode(AST_TYPE_IDENTIFIER, ttok);
        setTypeAST(typeNode, vtype);
        reaAdvance(p); // consume type keyword
    } else if (tokenIsIdentifierLike(p->current.type) && tokenIsNameToken(reaPeekToken(p).type)) {
        typeNode = reaNamedType(p, &vtype);
    }
    Token *nameTok = tokenIsIdentifierLike(p->current.type) ? copyCurrentTokenAsIdentifier(p) : NULL;
    if (!nameTok) {
        reaExpected(p, typeNode ? "the name of the constant after its type" : "a type and a name after 'const'");
        return NULL;
    }
    reaAdvance(p); // consume name

    // Fixed-size array constants mirror parseVarDecl: a '[' suffix after the
    // name wraps the element type in an AST_ARRAY_TYPE and promotes the
    // declared type to TYPE_ARRAY, e.g. `const int xs[3] = [1,2,3];`.
    if (p->current.type == REA_TOKEN_LEFT_BRACKET) {
        if (!typeNode) {
            reaGiveUp(p, p->current.line, "Array constant requires an element type");
            return NULL;
        }
        typeNode = parseArrayType(p, typeNode, &vtype, true);
    }

    if (!reaExpect(p, REA_TOKEN_EQUAL, "'=' and the value of the constant")) return NULL;
    AST *value = reaFitArrayValues(p, typeNode, parseExpression(p), nameTok->value, nameTok->line);
    if (!value || !reaExpect(p, REA_TOKEN_SEMICOLON, "';' after the value of the constant")) return NULL;
    return reaConstant(p, nameTok, typeNode, vtype, value);
}

static AST *parseTypeAlias(ReaParser *p) {
    reaAdvance(p); // consume 'type'
    if (!reaExpect(p, REA_TOKEN_ALIAS, "'alias' after 'type'")) return NULL;

    Token *aliasTok = tokenIsIdentifierLike(p->current.type) ? copyCurrentTokenAsIdentifier(p) : NULL;
    if (!aliasTok) {
        if (p->current.type != REA_TOKEN_EOF && isalpha((unsigned char)p->current.start[0])) {
            char name[64], why[96];
            reaQuoteToken(&p->current, name, sizeof(name));
            snprintf(why, sizeof(why), "type name %s is reserved", name);
            reaGiveUp(p, p->current.line, why);
        } else {
            reaExpected(p, "a name for the type after 'alias'");
        }
        return NULL;
    }
    reaAdvance(p); // consume alias identifier

    AST *typeParams = NULL;
    bool framePushed = false;

    if (typeNameAlreadyDefined(aliasTok->value)) {
        reaDiagf( "L%d: type alias '%s' already defined.\n", aliasTok->line, aliasTok->value);
        p->hadError = true;
    } else {
        AST *existing = lookupType(aliasTok->value);
        if (existing) {
            if (!existing->token) {
                reaDiagf( "L%d: type name '%s' is reserved.\n", aliasTok->line, aliasTok->value);
            } else {
                reaDiagf( "L%d: type alias '%s' already defined.\n", aliasTok->line, aliasTok->value);
            }
            p->hadError = true;
            if (!existing->token) {
                freeAST(existing);
            }
        }
    }

    if (p->current.type == REA_TOKEN_LESS) {
        framePushed = true;
        pushGenericFrame(p);
        reaAdvance(p); // consume '<'
        typeParams = parseGenericParameterList(p);
        if (!typeParams) {
            popGenericFrame(p);
            return NULL;
        }
    }

    AST *aliasType = reaExpect(p, REA_TOKEN_EQUAL, "'=' after the name of the type") ? parsePointerParamType(p) : NULL;
    if (aliasType && p->current.type == REA_TOKEN_LEFT_BRACKET) {
        reaGiveUp(p, p->current.line,
                  "a type alias can't stand for an array: give the size where the variable is declared, 'int a[3];'");
        aliasType = NULL;
    }
    if (!aliasType || !reaExpect(p, REA_TOKEN_SEMICOLON, "';' after the type")) {
        if (framePushed) {
            popGenericFrame(p);
        }
        if (typeParams) freeAST(typeParams);
        return NULL;
    }

    /* What stands for itself, by way of other aliases or not, is no type, and whoever looks for the type
     * behind it would never arrive. */
    for (AST *at = aliasType; at && !p->hadError && at->type == AST_TYPE_REFERENCE && at->token && at->token->value;
         at = lookupType(at->token->value)) {
        if (strcasecmp(at->token->value, aliasTok->value) == 0) {
            reaDiagf( "L%d: type alias '%s' stands for itself.\n", aliasTok->line, aliasTok->value);
            p->hadError = true;
        }
    }

    AST *typeDecl = newASTNode(AST_TYPE_DECL, aliasTok);
    setLeft(typeDecl, aliasType);
    setTypeAST(typeDecl, aliasType->var_type);
    if (typeParams && typeParams->child_count > 0) {
        typeDecl->extra = typeParams;
        typeParams->parent = typeDecl;
    } else if (typeParams) {
        freeAST(typeParams);
    }

    if (framePushed) {
        popGenericFrame(p);
    }

    if (aliasType->var_type == TYPE_VOID && aliasType->type == AST_TYPE_IDENTIFIER) {
        reaGiveUp(p, aliasTok->line, "a type alias can't stand for 'void': no value has that type");
    }
    if (!p->hadError) {
        insertType(aliasTok->value, aliasType);
    }
    return typeDecl;
}

static bool tokenIsKeyword(const ReaToken *tok, const char *keyword) {
    if (!tok || !tokenIsIdentifierLike(tok->type)) return false;
    size_t len = strlen(keyword);
    if ((size_t)tok->length != len) return false;
    return strncasecmp(tok->start, keyword, len) == 0;
}

static AST *parseImport(ReaParser *p) {
    // Grammar:
    //   #import (Identifier | StringLiteral) [as Identifier] (',' ...)* [';']
    reaAdvance(p); // consume '#import'
    AST *uses = newASTNode(AST_USES_CLAUSE, NULL);
    for (;;) {
        // A text's quotes are left out.
        size_t quote = p->current.type == REA_TOKEN_STRING ? 1 : 0;
        size_t length = p->current.length - 2 * quote;
        char *path = quote || tokenIsIdentifierLike(p->current.type) ? (char *)malloc(length + 1) : NULL;
        if (!path) {
            reaExpected(p, "the file of a module, as in '#import \"shapes.rea\";'");
            return uses;
        }
        memcpy(path, p->current.start + quote, length);
        path[length] = '\0';
        AST *importNode = newASTNode(AST_IMPORT, newToken(TOKEN_STRING_CONST, path, p->current.line, 0));
        free(path);
        addChild(uses, importNode);
        reaAdvance(p);

        if (tokenIsKeyword(&p->current, "as")) {
            reaAdvance(p); // consume 'as'
            Token *aliasTok = tokenIsIdentifierLike(p->current.type) ? copyCurrentTokenAsIdentifier(p) : NULL;
            if (!aliasTok) {
                reaExpected(p, "a name for the module after 'as'");
                return uses;
            }
            reaAdvance(p);
            setLeft(importNode, newASTNode(AST_VARIABLE, aliasTok));
        }
        if (p->current.type != REA_TOKEN_COMMA) break;
        reaAdvance(p);
    }
    // The end of its line ends it as well
    bool last = p->current.type == REA_TOKEN_EOF || p->current.line > p->previous.line;
    if (!last) reaExpect(p, REA_TOKEN_SEMICOLON, "';' after '#import'");
    return uses;
}

static bool isExportableType(ASTNodeType type) {
    switch (type) {
        case AST_VAR_DECL:
        case AST_CONST_DECL:
        case AST_TYPE_DECL:
        case AST_FUNCTION_DECL:
        case AST_PROCEDURE_DECL:
            return true;
        default:
            return false;
    }
}

static void markExported(AST *node) {
    if (!node || astNoRoomFor(node)) return;
    if (node->type == AST_COMPOUND || node->type == AST_BLOCK) {
        if (node->left) markExported(node->left);
        if (node->right) markExported(node->right);
        if (node->extra) markExported(node->extra);
        for (int i = 0; i < node->child_count; i++) {
            markExported(node->children[i]);
        }
        return;
    }
    if (isExportableType(node->type)) {
        node->is_exported = true;
    }
}

/* What a module declares and what it does stand in one list, in the order of the source: `int x = 1; x = 5; int y = x;`. */
static void appendModuleNode(AST *decls, AST *node) {
    if (!node) return;
    if (node->type != AST_COMPOUND || !node->is_global_scope) {
        addChild(decls, node);
        return;
    }
    for (int i = 0; i < node->child_count; i++) {
        if (node->children[i]) addChild(decls, node->children[i]);
        node->children[i] = NULL;
    }
    freeAST(node);
}

static AST *parseModule(ReaParser *p) {
    int module_line = p->current.line;
    reaAdvance(p); // consume 'module'

    Token *nameTok = tokenIsIdentifierLike(p->current.type) ? copyCurrentTokenAsIdentifier(p) : NULL;
    if (!nameTok) {
        reaExpected(p, "the name of the module after 'module'");
        return NULL;
    }
    nameTok->line = module_line;
    reaAdvance(p); // consume module name

    int from = p->current.line;
    if (!reaExpect(p, REA_TOKEN_LEFT_BRACE, "'{' after the name of the module")) return NULL;

    bool prevInModule = p->inModule;
    bool prevMark = p->markExport;
    const char* prevModuleName = p->currentModuleName;
    p->inModule = true;
    p->markExport = false;
    p->currentModuleName = nameTok->value;

    AST *moduleNode = newASTNode(AST_MODULE, nameTok);
    AST *block = newASTNode(AST_BLOCK, NULL);
    AST *decls = newASTNode(AST_COMPOUND, NULL);
    AST *stmts = newASTNode(AST_COMPOUND, NULL);
    decls->is_global_scope = true;
    stmts->is_global_scope = true;
    addChild(block, decls);
    addChild(block, stmts);
    setRight(moduleNode, block);

    int names = reaOpenNames(p);
    while (p->current.type != REA_TOKEN_RIGHT_BRACE && p->current.type != REA_TOKEN_EOF) {
        if (p->current.type == REA_TOKEN_SEMICOLON) {
            reaAdvance(p);
            continue;
        }
        AST *stmt = parseStatement(p);
        if (!stmt) break;
        appendModuleNode(decls, stmt);
    }
    reaCloseNames(p, names);
    reaExpectClosingBrace(p, "module", from);

    p->inModule = prevInModule;
    p->markExport = prevMark;
    p->currentModuleName = prevModuleName;
    return moduleNode;
}

/* Whether parseFactor() can begin with this token. */
static bool reaStartsExpression(ReaTokenType t) {
    switch (t) {
        case REA_TOKEN_PLUS_PLUS:
        case REA_TOKEN_MINUS_MINUS:
        case REA_TOKEN_SPAWN:
        case REA_TOKEN_SUPER:
        case REA_TOKEN_NEW:
        case REA_TOKEN_LEFT_BRACKET:
        case REA_TOKEN_NUMBER:
        case REA_TOKEN_STRING:
        case REA_TOKEN_TRUE:
        case REA_TOKEN_FALSE:
        case REA_TOKEN_NIL:
        case REA_TOKEN_MYSELF:
        case REA_TOKEN_MINUS:
        case REA_TOKEN_BANG:
        case REA_TOKEN_TILDE:
        case REA_TOKEN_LEFT_PAREN:
            return true;
        default:
            return tokenIsNameToken(t);
    }
}

/* A static member that was read: a function, a variable or several. */
static void addStaticMember(AST *statics, AST *decl, const char *cls, int line) {
    if (decl->type == AST_COMPOUND) {
        for (int i = 0; i < decl->child_count; i++) {
            if (decl->children[i]) addStaticMember(statics, decl->children[i], cls, line);
            decl->children[i] = NULL;
        }
        freeAST(decl);
        return;
    }
    if (decl->type == AST_VAR_DECL && decl->child_count > 0) reaNameStatic(decl->children[0]->token, cls);
    addChild(statics, decl);
}

/* The name of a member without that of its class. */
static const char *reaMemberName(const AST *member) {
    const Token *token = member && member->type == AST_VAR_DECL && member->child_count > 0 ? member->children[0]->token
                         : member ? member->token : NULL;
    if (!token || !token->value) return "";
    const char *own = strpbrk(token->value, ".$");
    return own ? own + 1 : token->value;
}

static void checkStaticMember(ReaParser *p, const AST *statics, int index, const AST *record, const AST *methods) {
    const AST *member = statics->children[index];
    const char *name = reaMemberName(member);
    bool twice = false;
    for (int i = 0; i < index; i++) twice = twice || strcasecmp(reaMemberName(statics->children[i]), name) == 0;
    for (int i = 0; i < record->child_count; i++) twice = twice || strcasecmp(reaMemberName(record->children[i]), name) == 0;
    for (int i = 0; i < methods->child_count; i++) twice = twice || strcasecmp(reaMemberName(methods->children[i]), name) == 0;
    if (!twice) return;
    const Token *token = member->type == AST_VAR_DECL ? member->children[0]->token : member->token;
    reaDiagf("L%d: the class has two members called '%s'.\n", token->line, name);
    p->hadError = true;
}

/* `enum Color { RED, GREEN = 5, BLUE }`: whole numbers with names, which count on from the one before. The type
 * is another name for int; a value is `RED` or `Color.RED`. Without a name the values are all there is. */
static AST *parseEnum(ReaParser *p) {
    reaAdvance(p); // consume 'enum'
    Token *name = p->current.type != REA_TOKEN_LEFT_BRACE ? copyCurrentTokenAsIdentifier(p) : NULL;
    int line = p->current.line;
    if (name && typeNameAlreadyDefined(name->value)) {
        char why[MAX_SYMBOL_LENGTH + 64];
        snprintf(why, sizeof(why), "type '%s' already defined", name->value);
        reaGiveUp(p, line, why);
        return NULL;
    }
    if (name) reaAdvance(p);
    int from = p->current.line;
    reaAdvance(p); // consume '{'
    AST *whole = newASTNode(AST_COMPOUND, NULL);
    whole->is_global_scope = p->functionDepth == 0;
    whole->i_val = 1;
    if (name) {
        AST *type = newASTNode(AST_TYPE_DECL, name), *same = reaInt64(line);
        setLeft(type, same);
        setTypeAST(type, TYPE_INT64);
        insertType(name->value, same);
        addChild(whole, type);
    }
    Token *before = NULL;
    while (p->current.type != REA_TOKEN_RIGHT_BRACE) {
        Token *item = tokenIsIdentifierLike(p->current.type) ? copyCurrentTokenAsIdentifier(p) : NULL;
        if (!item) {
            reaExpected(p, "a name in the list of 'enum'");
            return whole;
        }
        reaAdvance(p);
        for (int i = 0; i < whole->child_count; i++) {
            const AST *other = whole->children[i];
            if (other->type != AST_CONST_DECL || strcasecmp(other->token->value, item->value) != 0) continue;
            char why[MAX_SYMBOL_LENGTH + 64];
            snprintf(why, sizeof(why), "'%s' stands twice in the list of 'enum'", item->value);
            reaGiveUp(p, item->line, why);
            return whole;
        }
        AST *value;
        if (p->current.type == REA_TOKEN_EQUAL) {
            reaAdvance(p);
            value = parseConditional(p);
            if (!value) return whole;
        } else {
            value = newASTNode(AST_NUMBER, newToken(TOKEN_INTEGER_CONST, before ? "1" : "0", item->line, 0));
            setTypeAST(value, TYPE_INT64);
            value->i_val = before ? 1 : 0;
            if (before) {
                AST *next = newASTNode(AST_BINARY_OP, newToken(TOKEN_PLUS, "+", item->line, 0));
                setLeft(next, reaVariable(before->value, TYPE_INT64, item->line));
                setRight(next, value);
                setTypeAST(next, TYPE_INT64);
                value = next;
            }
        }
        for (int qualified = 0; qualified < (name ? 2 : 1) && !p->hadError; qualified++) {
            Token *called = newToken(TOKEN_IDENTIFIER, item->value, item->line, 0);
            if (qualified) reaNameStatic(called, name->value);
            addChild(whole, reaConstant(p, called, reaInt64(item->line), TYPE_INT64, qualified ? copyAST(value) : value));
            freeToken(called);
        }
        if (before) freeToken(before);
        before = item;
        if (p->hadError) return whole;
        if (p->current.type != REA_TOKEN_COMMA) break;
        reaAdvance(p);
    }
    if (before) freeToken(before);
    if (name) freeToken(name);
    reaExpectClosingBrace(p, "enum", from);
    if (p->current.type == REA_TOKEN_SEMICOLON) reaAdvance(p);
    return whole;
}

static AST *parseStatement(ReaParser *p) {
    if (reaNestedTooDeeply(p)) return NULL;
    if (p->current.length == 4 && strncmp(p->current.start, "enum", 4) == 0 &&
        (reaPeekToken(p).type == REA_TOKEN_LEFT_BRACE ||
         (tokenIsIdentifierLike(reaPeekToken(p).type) && reaPeekToken2(p).type == REA_TOKEN_LEFT_BRACE))) {
        return parseEnum(p);
    }
    if (p->current.type == REA_TOKEN_EXPORT) {
        int line = p->current.line;
        reaAdvance(p); // consume 'export'
        if (!p->inModule) {
            reaDiagf( "L%d: 'export' is only valid inside a module.\n", line);
            p->hadError = true;
        }
        bool prevMark = p->markExport;
        p->markExport = true;
        AST *decl = parseStatement(p);
        p->markExport = prevMark;
        if (decl && !isExportableType(decl->type) && !(decl->type == AST_COMPOUND && decl->i_val == 1) &&
            !(decl->type == AST_COMPOUND && decl->is_global_scope)) {
            reaGiveUp(p, line, "'export' stands before a declaration, and this is none");
        }
        if (decl && p->inModule) {
            markExported(decl);
        }
        return decl;
    }

    if (p->current.type == REA_TOKEN_MODULE) {
        return parseModule(p);
    }

    if (p->current.type == REA_TOKEN_TYPE) {
        return parseTypeAlias(p);
    }

    if (p->current.type == REA_TOKEN_CLASS) {
        // class Name { field declarations ; ... }
        
        reaAdvance(p); // consume 'class'
        Token *classNameTok = tokenIsIdentifierLike(p->current.type) ? copyCurrentTokenAsIdentifier(p) : NULL;
        if (!classNameTok) {
            reaExpected(p, "the name of the class after 'class'");
            return NULL;
        }
        reaAdvance(p); // consume class name

        // Optional 'extends' <Identifier>
        AST *parentRef = NULL;
        if (p->current.type == REA_TOKEN_EXTENDS) {
            reaAdvance(p); // consume extends
            Token *ptypeTok = tokenIsIdentifierLike(p->current.type) ? copyCurrentTokenAsIdentifier(p) : NULL;
            if (!ptypeTok) {
                reaExpected(p, "the name of a class after 'extends'");
                return NULL;
            }
            parentRef = newASTNode(AST_TYPE_REFERENCE, ptypeTok);
            reaAdvance(p);
        }
        int from = p->current.line;
        if (!reaExpect(p, REA_TOKEN_LEFT_BRACE, parentRef ? "'{' after the name of the parent class"
                                                          : "'{' or 'extends' after the name of the class")) return NULL;

        // Parse class body. The record node carries the class-name token so
        // type-table entries for classes are distinguishable from the
        // transient token-less builtin nodes rea_lookupType fabricates
        // (callers free those; they must never free a table entry).
        AST *recordAst = newASTNode(AST_RECORD_TYPE, classNameTok);
        if (parentRef) setExtra(recordAst, parentRef);
        /* The first field of an object leads to the table of its class's methods.
         * The class that extends nothing declares it, for all that extend that one. */
        if (!parentRef) {
            Token *vtTok = newToken(TOKEN_IDENTIFIER, "__vtable", classNameTok->line, 0);
            AST *vtVar = newASTNode(AST_VARIABLE, vtTok);
            setTypeAST(vtVar, TYPE_POINTER);

            AST *vtType = newASTNode(AST_POINTER_TYPE, NULL);
            setTypeAST(vtType, TYPE_POINTER);

            AST *vtDecl = newASTNode(AST_VAR_DECL, NULL);
            addChild(vtDecl, vtVar);
            setRight(vtDecl, vtType);
            setTypeAST(vtDecl, TYPE_POINTER);
            addChild(recordAst, vtDecl);
        }
        // Pre-register the class before parsing its body so self-referential
        // fields (e.g. a linked-list `M next;`) resolve to the class and take
        // the pointer path in parseVarDecl instead of being left as an
        // unresolved reference that later embeds the record into itself
        // (infinite recursion in createEmptyRecord). The post-body
        // insertType below re-registers the completed layout.
        if (classNameTok->value) {
            insertType(classNameTok->value, recordAst);
        }
        AST *methods = newASTNode(AST_COMPOUND, NULL), *statics = newASTNode(AST_COMPOUND, NULL);
        const char* prevClass = p->currentClassName;
        const char* prevParent = p->currentParentClassName;
        int prevIndex = p->currentMethodIndex;
        int outerNames = p->classNames, outerScopes = p->classScopes;
        p->classNames = reaOpenNames(p);
        p->classScopes = p->innerScopes;
        p->currentClassName = classNameTok->value;
        p->currentParentClassName = parentRef && parentRef->token ? parentRef->token->value : NULL;
        p->currentMethodIndex = 0;
        while (p->current.type != REA_TOKEN_RIGHT_BRACE && p->current.type != REA_TOKEN_EOF) {
            if (p->current.type == REA_TOKEN_SEMICOLON) {
                reaAdvance(p); // behind the '}' of a method
                continue;
            }
            AST *decl = NULL;
            ReaTokenType next = reaPeekToken(p).type;
            bool isStatic = p->current.length == 6 && strncmp(p->current.start, "static", 6) == 0 &&
                            (next == REA_TOKEN_CONST || tokenIsNameToken(next));
            if (isStatic) reaAdvance(p); // a constant belongs to the class anyway
            int line = p->current.line;
            if (p->current.type == REA_TOKEN_CONST) {
                decl = parseConstDecl(p);
            } else if (tokenIsNameToken(p->current.type)) {
                p->inStatic = isStatic;
                decl = parseVarDecl(p);
                p->inStatic = false;
                if (decl && isStatic) {
                    addStaticMember(statics, decl, classNameTok->value, line);
                    continue;
                }
            }
            if (!decl) {
                reaReportExpected(p, "a field or a method of the class", true); // unless it is said already
                break;
            }
            if (decl->type == AST_COMPOUND) {
                for (int di = 0; di < decl->child_count; di++) {
                    if (decl->children[di]) addChild(recordAst, decl->children[di]);
                    decl->children[di] = NULL;
                }
                freeAST(decl);
            } else if (decl->type == AST_FUNCTION_DECL || decl->type == AST_PROCEDURE_DECL) {
                addChild(methods, decl);
            } else {
                addChild(recordAst, decl);
            }
        }
        reaCloseNames(p, p->classNames);
        p->classNames = outerNames;
        p->classScopes = outerScopes;
        reaExpectClosingBrace(p, "class", from);

        for (int i = 0; i < statics->child_count; i++) checkStaticMember(p, statics, i, recordAst, methods);
        p->currentClassName = prevClass;
        p->currentParentClassName = prevParent;
        p->currentMethodIndex = prevIndex;

        // Build TYPE_DECL(Name = <recordAst>) and register type
        AST *typeDecl = newASTNode(AST_TYPE_DECL, classNameTok);
        setLeft(typeDecl, recordAst);

        // Register the type into the global type table
        if (classNameTok && classNameTok->value) {
            insertType(classNameTok->value, recordAst);
        }
        // Return both type and methods in a compound so top-level gets both
        AST *bundle = newASTNode(AST_COMPOUND, NULL);
        bundle->is_global_scope = true; // mark for top-level flattening
        addChild(bundle, typeDecl);
        for (int i = 0; i < statics->child_count; i++) {
            addChild(bundle, statics->children[i]);
            statics->children[i] = NULL;
        }
        freeAST(statics);
        // append methods
        if (methods && methods->child_count > 0) {
            for (int mi = 0; mi < methods->child_count; mi++) {
                addChild(bundle, methods->children[mi]);
                methods->children[mi] = NULL;
            }
            methods->child_count = 0;
        }
        freeAST(methods);
        return bundle;
    }
    if (p->current.type == REA_TOKEN_SEMICOLON) {
        reaAdvance(p);
        return newASTNode(AST_COMPOUND, NULL); // an empty statement, as in `while (step()) ;`
    }
    if (p->current.type == REA_TOKEN_LEFT_BRACE) {
        return parseBlock(p);
    }
    if (p->current.type == REA_TOKEN_IF) {
        return parseIf(p);
    }
    if (p->current.type == REA_TOKEN_WHILE || p->current.type == REA_TOKEN_DO || p->current.type == REA_TOKEN_FOR ||
        p->current.type == REA_TOKEN_SWITCH) {
        ReaTokenType what = p->current.type;
        int breakTries = p->breakTries, loopTries = p->loopTries;
        p->breakTries = p->tries;
        if (what != REA_TOKEN_SWITCH) p->loopTries = p->tries;
        AST *loop = what == REA_TOKEN_WHILE ? parseWhile(p) : what == REA_TOKEN_DO ? parseDoWhile(p)
                    : what == REA_TOKEN_FOR ? parseFor(p) : parseSwitch(p);
        p->breakTries = breakTries;
        p->loopTries = loopTries;
        return loop;
    }
    if (p->current.type == REA_TOKEN_MATCH && looksLikeMatchStatement(p)) {
        return parseMatch(p);
    }
    if (p->current.type == REA_TOKEN_TRY) {
        return parseTry(p);
    }
    if (p->current.type == REA_TOKEN_THROW) {
        return parseThrow(p);
    }
    if (p->current.type == REA_TOKEN_BREAK || p->current.type == REA_TOKEN_CONTINUE) {
        return parseBreak(p);
    }
    if (p->current.type == REA_TOKEN_CONST) {
        return parseConstDecl(p);
    }
    if (p->current.type == REA_TOKEN_IMPORT) {
        return parseImport(p);
    }
    if (p->current.type == REA_TOKEN_JOIN) {
        return parseJoin(p);
    }
    if (p->current.type == REA_TOKEN_RETURN) {
        return parseReturn(p);
    }
    if (reaAtDeclaration(p)) {
        return parseVarDecl(p);
    }
    const char *astray = NULL; // a word that can't begin a statement, and what is wrong with it
    switch (p->current.type) {
        case REA_TOKEN_ELSE:    astray = "this 'else' has no 'if' before it"; break;
        case REA_TOKEN_CASE:    astray = "this 'case' is in no 'switch' or 'match'"; break;
        case REA_TOKEN_DEFAULT: astray = "this 'default' is in no 'switch' or 'match'"; break;
        case REA_TOKEN_CATCH:   astray = "this 'catch' has no 'try' before it"; break;
        default: break;
    }
    if (astray) {
        reaGiveUp(p, p->current.line, astray);
        return NULL;
    }
    if (!reaStartsExpression(p->current.type)) {
        reaReportExpected(p, "a statement", true);
        return NULL;
    }
    int line = p->current.line;
    AST *expr = parseExpressionStatement(p);
    if (expr && expr->type == AST_PROCEDURE_CALL && !expr->left && p->current.type == REA_TOKEN_LEFT_BRACE) {
        // `main() { ... }`
        reaGiveUp(p, line, "a function needs a type before its name, 'void' if it returns nothing");
    }
    if (!expr || !reaExpect(p, REA_TOKEN_SEMICOLON, "';' after the statement")) return NULL;
    if (expr->type == AST_ASSIGN) {
        return expr; // assignments act as statements directly
    }
    AST *stmt = newASTNode(AST_EXPR_STMT, expr->token);
    setLeft(stmt, expr);
    return stmt;
}

/* --- Forward-referenced class fields --------------------------------------
 * While parsing `class A { B b; }` with B declared later in the file,
 * lookupType("B") fails, so parseVarDecl leaves the field as a bare
 * AST_TYPE_REFERENCE with TYPE_UNKNOWN instead of the pointer-to-class shape
 * it builds for already-known classes. pscal-core's makeValueForType then
 * resolves the name at `new` time and EMBEDS a B record inline — one field
 * silently gets record semantics while every other class-typed field is a
 * nil reference. Once the whole file has parsed, every class is in the type
 * table, so revisit unresolved references and rewrite the ones that turned
 * out to name a class/record into the pointer shape. Names that still do not
 * resolve (generic type parameters, genuine unknowns) are left untouched. */
static bool reaRefResolvesToClass(AST *ref) {
    if (!ref || ref->type != AST_TYPE_REFERENCE || ref->var_type != TYPE_UNKNOWN) return false;
    if (!ref->token || !ref->token->value) return false;
    AST *resolved = lookupType(ref->token->value);
    if (!resolved) return false;
    bool classLike = resolved->type == AST_RECORD_TYPE ||
                     resolved->var_type == TYPE_RECORD ||
                     resolved->var_type == TYPE_POINTER; /* mirror parseVarDecl */
    /* rea_lookupType fabricates transient token-less AST_VARIABLE nodes for
     * builtin names; those are ours to free (same rule as parseVarDecl). */
    if (!resolved->token && resolved->type == AST_VARIABLE) {
        freeAST(resolved);
    }
    return classLike;
}

static AST *reaWrapClassRefInPointer(AST *ref) {
    setTypeAST(ref, TYPE_RECORD);
    AST *ptrNode = newASTNode(AST_POINTER_TYPE, NULL);
    setTypeAST(ptrNode, TYPE_POINTER);
    setRight(ptrNode, ref);
    return ptrNode;
}

void reaResolveForwardClassRefs(AST *node) {
    if (!node || astNoRoomFor(node)) return;
    if (node->type == AST_TYPE_DECL && node->left &&
        node->left->type == AST_RECORD_TYPE &&
        node->token && node->token->value) {
        /* insertType deep-copies, so the type table's entry for this class
         * (registered mid-parse) still holds the unresolved reference the
         * program AST does. rea_lookupType returns the table's own AST, so
         * fix it in place as well — createEmptyRecord builds `new` instances
         * from the table copy, not from the program AST. */
        AST *entry = lookupType(node->token->value);
        if (entry && entry != node->left) {
            if (!entry->token && entry->type == AST_VARIABLE) {
                freeAST(entry); /* transient builtin (see reaRefResolvesToClass) */
            } else if (entry->type == AST_RECORD_TYPE) {
                reaResolveForwardClassRefs(entry);
            }
        }
    }
    if ((node->type == AST_VAR_DECL || node->type == AST_CONST_DECL) && reaRefResolvesToClass(node->right)) {
        setRight(node, reaWrapClassRefInPointer(node->right));
        setTypeAST(node, TYPE_POINTER);
        for (int i = 0; i < node->child_count; i++) {
            AST *v = node->children[i];
            if (v && v->type == AST_VARIABLE && v->var_type == TYPE_UNKNOWN) {
                setTypeAST(v, TYPE_POINTER);
            }
        }
    } else if (node->type == AST_ARRAY_TYPE && reaRefResolvesToClass(node->right)) {
        /* array of a forward-declared class: elements are references too */
        setRight(node, reaWrapClassRefInPointer(node->right));
    }
    reaResolveForwardClassRefs(astOwnLeft(node));
    reaResolveForwardClassRefs(node->right);
    reaResolveForwardClassRefs(node->extra);
    for (int i = 0; i < node->child_count; i++) {
        reaResolveForwardClassRefs(node->children[i]);
    }
}

static char *reaPreprocessNoting(const char *source, PreprocFault *fault) {
    const char *defines[1] = {NULL};
    int count = 0;
#ifdef SDL
    defines[count++] = "SDL_ENABLED";
#endif
    return preprocessConditionals(source, defines, count, fault);
}

char *reaPreprocess(const char *source, bool *wrong) {
    PreprocFault fault;
    char *plain = reaPreprocessNoting(source, &fault);
    if (wrong) *wrong = fault.line > 0;
    return plain;
}

static AST *parseReaSource(const char *source);

AST *parseRea(const char *source) {
    g_reaGaveUp = false;
    PreprocFault fault;
    char *plain = reaPreprocessNoting(source, &fault);
    if (fault.line > 0) reaDiagf("L%d: %s.\n", fault.line, fault.text);
    size_t tokens = tokenArenaMark();
    AST *program = fault.line > 0 ? NULL : parseReaSource(plain ? plain : source);
    tokenArenaRelease(tokens);
    free(plain);
    return program;
}

static AST *parseReaSource(const char *source) {
    ReaParser p = {0};
    reaInitLexer(&p.lexer, source);
    p.current = (ReaToken){.type = REA_TOKEN_EOF, .start = source, .length = 0, .line = 1};
    p.writeLine = 0;
    p.currentFunctionType = TYPE_VOID;
    p.hadError = false;
    p.currentClassName = NULL;
    p.currentParentClassName = NULL;
    p.currentModuleName = NULL;
    p.currentMethodIndex = 0;
    p.functionDepth = 0;
    p.inModule = false;
    p.markExport = false;
    p.genericTypeNames = NULL;
    p.genericTypeCount = 0;
    p.genericTypeCapacity = 0;
    p.genericFrameStack = NULL;
    p.genericFrameDepth = 0;
    p.genericFrameCapacity = 0;
    p.innerNames = NULL;
    p.innerNameCount = 0;
    p.innerNameCapacity = 0;
    p.innerScopes = 0;
    p.classNames = 0;
    p.classScopes = 0;
    g_reaParseDiagCount = 0; /* count only THIS parse's diagnostics (silent-failure backstop) */
    g_reaGaveUp = false;
    reaAdvance(&p);

    AST *program = newASTNode(AST_PROGRAM, NULL);
    AST *block = newASTNode(AST_BLOCK, NULL);
    setRight(program, block);

    AST *decls = newASTNode(AST_COMPOUND, NULL);
    AST *stmts = newASTNode(AST_COMPOUND, NULL);
    addChild(block, decls);
    addChild(block, stmts);

    while (p.current.type != REA_TOKEN_EOF && !p.hadError) {
        if (p.current.type == REA_TOKEN_SEMICOLON) {
            reaAdvance(&p); // behind the '}' of a class or a function, for one
            continue;
        }
        if (p.current.type == REA_TOKEN_RIGHT_BRACE) {
            reaGiveUp(&p, p.current.line, "this '}' ends nothing: every '{' before it has its own");
            break;
        }
        AST *stmt = parseStatement(&p);
        if (!stmt) {
            p.hadError = true;
            break;
        }

        // A variable declaration stays in the statement list, unlike the other
        // top-level forms. Rea lets one sit between two statements, and what it
        // initializes to depends on everything that ran before it -- hoisting it
        // into `decls` would compile `int a = 1; a = 5; int b = a;` so that `b`
        // reads `a` before the assignment. Its slot is still defined ahead of
        // the program (the compiler hoists that much), so a declaration is
        // visible everywhere regardless of where its initializer runs. This is
        // the same reasoning that keeps a function body a plain ordered compound
        // (see parseFunctionDecl above).
        if (stmt->type == AST_COMPOUND && stmt->is_global_scope) {
            for (int i = 0; i < stmt->child_count; i++) {
                AST *child = stmt->children[i];
                if (!child) continue;
                if (child->type == AST_FUNCTION_DECL || child->type == AST_PROCEDURE_DECL ||
                    child->type == AST_TYPE_DECL || child->type == AST_CONST_DECL) {
                    addChild(decls, child);
                    
                } else {
                    addChild(stmts, child);
                    
                }
                stmt->children[i] = NULL;
            }
            freeAST(stmt);
        } else if (stmt->type == AST_FUNCTION_DECL || stmt->type == AST_PROCEDURE_DECL ||
                   stmt->type == AST_TYPE_DECL || stmt->type == AST_CONST_DECL || stmt->type == AST_MODULE ||
                   stmt->type == AST_USES_CLAUSE) {
            for (int i = 0; stmt->type == AST_MODULE && i < decls->child_count; i++) {
                if (decls->children[i]->type == AST_MODULE && !p.hadError) {
                    reaGiveUp(&p, stmt->token->line, "a file holds one module: put the second one into a file of its own");
                }
            }
            addChild(decls, stmt);
            
        } else {
            addChild(stmts, stmt);
            
        }
    }

    int too_deep = p.hadError ? 0 : astTooDeepLine(program);
    if (too_deep) reaGiveUp(&p, too_deep, PSCAL_NESTED_TOO_DEEPLY);

    /* All classes are registered now; give forward-referenced class fields
     * the same pointer semantics backward references get (see helpers above). */
    if (!p.hadError) {
        reaResolveForwardClassRefs(program);
    }

    // Optional strict validation for top-level structure issues (e.g., accidental use of 'myself' at top level).
    if (!p.hadError && g_rea_strict_mode) {
        for (int i = 0; i < stmts->child_count && !p.hadError; i++) {
            AST* s = stmts->children[i];
            if (strictScanTop(s)) {
                int l = s && s->token ? s->token->line : 0;
                reaDiagf( "L%d: Strict mode error: disallowed construct at top level (e.g., 'myself' or 'return').\n", l);
                p.hadError = true;
                break;
            }
        }
    }

    clearGenericState(&p);
    reaCloseNames(&p, 0);
    free(p.innerNames);

    /* Silent-failure backstop: a parse failure that set p.hadError but reported
     * nothing (a NULL propagated up a chain that only set the flag) used to exit
     * with empty stderr -- the worst case for humans and LLM repair loops
     * (nothing to react to). Emit one clear error anchored at wherever parsing
     * stalled so a failure is never silent. Mirrors aether ast_parser.c. */
    if (p.hadError && g_reaParseDiagCount == 0) {
        if (p.current.type == REA_TOKEN_EOF) {
            reaDiagf("L%d: syntax error: unexpected end of input; "
                     "a declaration or statement is incomplete.\n",
                     p.current.line > 0 ? p.current.line : 1);
        } else {
            reaDiagf("L%d: syntax error: unexpected token '%.*s'; "
                     "this construct could not be parsed.\n",
                     p.current.line > 0 ? p.current.line : 1,
                     p.current.start ? (int)p.current.length : 1,
                     p.current.start ? p.current.start : "?");
        }
    }

    if (p.hadError) {
        freeAST(program);
        return NULL;
    }

    /* A #import'ed dependency file is not the program, so it has no entry
     * point to invoke (see the registration guard in the function tail: only
     * the entry file's own main is ever the entry point). Its top-level
     * statements still run as module initialisation, but a bare `main();`
     * written for the file's standalone self-test is dropped, and none is
     * inserted below. Compiled into initialisation, that call binds to the
     * importer's main by bare name and runs it before the program starts. */
    if (reaFrontendIsParsingLibraryFile()) {
        int kept = 0;
        for (int i = 0; i < stmts->child_count; i++) {
            AST *s = stmts->children[i];
            AST *call = (s && s->type == AST_EXPR_STMT) ? s->left : s;
            if (call && call->type == AST_PROCEDURE_CALL && call->child_count == 0 &&
                call->token && call->token->value && strcasecmp(call->token->value, "main") == 0) {
                freeAST(s);
                continue;
            }
            stmts->children[kept++] = s;
        }
        stmts->child_count = kept;
        return program;
    }

    // If a function or procedure named 'main' is declared and there are no
    // top-level statements, insert an implicit call to `main` so the VM
    // executes user code on program start. A top-level variable declaration
    // sits in `stmts` to keep its position (see the routing above), but it is
    // a declaration, not user code -- a file that is nothing but globals and a
    // `main` still needs the implicit call.
    bool has_main = false;
    int main_line = 0;
    bool has_app = false;
    bool has_executable_stmt = false;
    for (int i = 0; i < decls->child_count; i++) {
        AST *d = decls->children[i];
        if (!d) continue;

        if ((d->type == AST_FUNCTION_DECL || d->type == AST_PROCEDURE_DECL) &&
            d->token && d->token->value &&
            strcasecmp(d->token->value, "main") == 0) {
            has_main = true;
            main_line = d->token->line;
        }
    }
    for (int i = 0; i < stmts->child_count; i++) {
        AST *s = stmts->children[i];
        if (!s) continue;
        if (s->type != AST_VAR_DECL) {
            has_executable_stmt = true;
            continue;
        }
        if (s->child_count > 0 && s->children[0] && s->children[0]->token &&
            s->children[0]->token->value &&
            strcasecmp(s->children[0]->token->value, "app") == 0) {
            has_app = true;
        }
    }
    if (!has_executable_stmt) {
        if (has_main) {
            Token *mainTok = newToken(TOKEN_IDENTIFIER, "main", main_line, 0);
            AST *call = newASTNode(AST_PROCEDURE_CALL, mainTok);
            AST *stmt = newASTNode(AST_EXPR_STMT, call->token);
            setLeft(stmt, call);
            addChild(stmts, stmt);
        } else if (has_app) {
            Token *appTok = newToken(TOKEN_IDENTIFIER, "app", 0, 0);
            AST *appVar = newASTNode(AST_VARIABLE, appTok);
            setTypeAST(appVar, TYPE_UNKNOWN);
            Token *runTok = newToken(TOKEN_IDENTIFIER, "run", 0, 0);
            AST *call = newASTNode(AST_PROCEDURE_CALL, runTok);
            setLeft(call, appVar);
            addChild(call, appVar);
            AST *stmt = newASTNode(AST_EXPR_STMT, runTok);
            setLeft(stmt, call);
            addChild(stmts, stmt);
        }
    }

    return program;
}
