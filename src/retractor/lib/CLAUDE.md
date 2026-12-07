# RQL grammar and parser - known pitfalls

Applies to `RQL.g4`, `RQLParser.cpp` and `expressionEvaluator.cpp` in this directory. `rule_guards` rejects `COMMA` in `function_call` and a function name that collides with a lexer token; `every_rql_function_has_an_evaluator_branch` requires an evaluator branch for each row of `kRqlFunctions` (`src/include/rqlFunctions.hpp`, the only list of legal names - adding a function needs no grammar edit).

**Why no `COMMA` in function arguments.** `select_list` separates expressions with `COMMA`, and ANTLR4 SLL mode ignores call-stack context, so `f(a, b)` in a multi-item SELECT parses as `f(a)` followed by the list item `b`.

**Two-argument functions.** The grammar has exactly two shapes - `f(expr)` and `f(expr : int_const)`. The second belongs to `to_string` alone: `N` (a literal or a `LET` constant `?NAME`, #440) is the declared output field width carried in the token as `IDXPAIR`, not a value on the stack. A future function taking two **evaluated** arguments needs one more grammar alternative (`fn=ID '(' expression_factor ( COLON expression_factor )* ')'` is verified to parse) plus the arity row.

**`MIN`, `MAX`, `AVG`, `SUMC` are lexer tokens**, so a scalar minimum needs another name. They serve the stream reducer `MIN(s)` in `FROM` and the record-window aggregate `MIN(expr : N)` in a `SELECT` expression (`window_agg`), which shares the `expr : N` shape with `to_string` but not its meaning.
