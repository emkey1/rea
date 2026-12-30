#ifndef REA_PARSER_H
#define REA_PARSER_H

#include <stdbool.h>
#include "rea/lexer.h"
#include "ast/ast.h"

AST *parseRea(const char *source);

/* The source without the `#ifdef` lines and the branches of them that are off, for the program and
 * for each module (parseRea does this). `wrong` may be NULL; it says whether something is. */
char *reaPreprocess(const char *source, bool *wrong);

/* The file of the module that is parsed next, for its messages; NULL for the program itself, whose
 * messages name the line only. Returns what it was. */
const char *reaSwapModulePath(const char *path);

void reaSetStrictMode(int enable);

/* The value after `=` of a field in a class: whether it is a constant at all, and whether a field of `type`
 * can hold it; `why` says what is wrong with it if not. */
bool reaIsConstantDefault(const AST *value);
bool reaDefaultFits(const AST *value, VarType type, char *why, size_t size);

/* What a type is called in Rea: `int` and not INT64. */
const char *reaKindName(VarType type);

/* Rewrites AST_VAR_DECL (and array-of-class) type references that were left
 * as bare AST_TYPE_REFERENCE/TYPE_UNKNOWN at parse time into the pointer
 * shape once their name resolves to a class/record in the type table.
 * parseRea() calls this once for same-file forward-declared classes; the
 * semantic analyzer calls it again after module imports load, since an
 * imported class's type isn't registered until then. Safe to call repeatedly:
 * refs that already resolved (or still don't) are left untouched. */
void reaResolveForwardClassRefs(AST *node);

#endif
