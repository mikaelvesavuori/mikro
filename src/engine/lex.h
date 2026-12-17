#ifndef MIKRO_LEX_H
#define MIKRO_LEX_H

#include "common.h"
#include "value.h"

typedef enum {
    TOK_EOF = 0,
    TOK_ERROR,
    TOK_ID,
    /* private name: # + IdentifierName (the '#' included in .id) */
    TOK_PNAME,
    TOK_STRING,
    TOK_NUMBER,
    TOK_LPAREN,
    TOK_RPAREN,
    TOK_DOT,
    TOK_COMMA,
    TOK_SEMI,
    TOK_PLUS,
    TOK_MINUS,
    TOK_STAR,
    TOK_SLASH,
    TOK_PERCENT,
    TOK_ASSIGN,   /* =  */
    TOK_PLUSEQ,  /* += */
    TOK_MINEQ,   /* -= */
    TOK_STAREQ,  /* *= */
    TOK_SLASHEQ, /* /= */
    TOK_PCTEQ,   /* %= */
    TOK_EQEQ,     /* == */
    TOK_EQEQEQ,   /* === */
    TOK_BANG,     /* ! */
    TOK_BANGEQ,   /* != */
    TOK_BANGEQEQ, /* !== */
    TOK_LT,
    TOK_GT,
    TOK_LE,
    TOK_GE,
    TOK_ANDAND,
    TOK_OROR,
    TOK_LBRACE,
    TOK_RBRACE,
    TOK_COLON,
    TOK_LBRACKET,
    TOK_RBRACKET,
    TOK_ARROW, /* => */
    TOK_PLUSPLUS,
    TOK_MINUSMINUS,
    TOK_ELLIPSIS, /* ... (spread in literals/calls; rest in patterns) */
    TOK_QUESTION, /* ? */
    TOK_TPL_TEXT, /* template segment ending at ${ — more follows */
    TOK_TPL_END,  /* template's final segment, closed by ` (also stands
                     alone for a template with no interpolations) */
    TOK_REGEX,    /* /pattern/flags — .str is source, .id is flags  */
    TOK_NULLISH,  /* ??  */
    TOK_OPTCHAIN, /* ?.  (not followed by a digit: `a?.5:3` is ternary) */
    /* bitwise family (appended — no renumbering) */
    TOK_AMP, TOK_AMPEQ,   /* &  &=  */
    TOK_PIPE, TOK_PIPEEQ, /* |  |=  */
    TOK_CARET, TOK_CARETEQ, /* ^  ^=  */
    TOK_TILDE,              /* ~  */
    TOK_SHL, TOK_SHLEQ,     /* <<  <<= */
    TOK_SHR, TOK_SHREQ,     /* >>  >>= */
    TOK_USHR, TOK_USHREQ,   /* >>>  >>>= */
    TOK_POW, TOK_POWEQ,     /* **   **=   */
    TOK_ANDANDEQ, TOK_OROREQ, TOK_NULLISHEQ, /* &&=  ||=  ??= */
} TokenType;

typedef struct {
    TokenType type;
    MString* str; /* owned; TOK_STRING/TOK_TPL_* only */
    char* id;     /* owned; TOK_ID/TOK_PNAME only — caller frees */
    MValue num;   /* TOK_NUMBER only — IEEE-754 double already in the word */
    size_t pos;   /* source offset, for diagnostics */
    int nlb;      /* a line terminator (or a comment holding one) precedes
                     this token — the driver for real ASI: a missing ';'
                     is legal only where this flag says a line ended */
    int esc;      /* an identifier built with \uXXXX escapes — forever an
                     identifier: never dispatches as a keyword (spec's
                     escaped-keyword rule: f\u006fr is a binding) */
    MString* rawStr; /* owned; TOK_TPL_* only — the trv of the
                     segment, the exact source slice (escapes and raw
                     bytes verbatim); never undefined */
    int cookedInvalid; /* TOK_TPL_*: the cooked payload is NotEscapeSequence-
                     vitiated — the template's cooked element is undefined
                     (tagged) or an early SyntaxError (untagged) */
    int contTpl; /* TOK_TPL_*: produced by an interpolation's closing
                    '}' — this segment continues an enclosing template,
                    it is never a tag head (the disambiguator between
                    a continuation and a tagged head at a '}' boundary) */
} Token;

typedef struct {
    const char* src;
    size_t pos;
    size_t len;
    int canRegex; /* a '/' here opens a regex literal; division otherwise */
    /* template state: one slot per open ${ interpolation (nested templates
     * inside interpolations stack); tbrace counts the '{' depth of each
     * interpolation so a lone '}' there closes the interpolation instead
     * of a block. Mode is positional, so Lexer copies stay consistent. */
    int tstack;
    int tbrace[8];
    /* control-paren tracking: a ')' that closed the header of an
     * if/for/while/switch/catch statement is followed by a statement
     * position, where a '/' opens a regex literal — unlike a closing
     * ')' of a call or grouping, which is a value and yields division */
    int parenDepth;
    uint8_t pcontrol[32];
    int pendingKw; /* the last token was for/while/if/switch/catch */
    int sawNL;     /* lex_next's driver: a newline preceded the token it
                      just produced (whitespace, or inside a comment) */
    int afterBlock;/* set by the parser after a statement-level '}' (block,
                      class body): the very next token sits in statement
                      position, so a '/' opens a regex literal — the one
                      slice of regex/divide disambiguation the lexer takes
                      as parser feedback. One-shot: consumed by the next
                      token's final canRegex assignment. */
} Lexer;

void lex_init(Lexer* lx, const char* src, size_t len);

/* Returns the next token. Diagnostics are printed on TOK_ERROR. */
Token lex_next(Lexer* lx);

#endif
