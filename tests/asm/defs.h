/* Macros for tests/asm/directives.S: the preprocessor runs on an assembly
 * file as on C, so a header may give it macros. */
#define CONST 42
#define VERSION 7
#define BYTES 8

/* the entry of a function: visible, a function in the symbol table, named */
#define ENTRY(name) .global name; .type name, %function; name:
