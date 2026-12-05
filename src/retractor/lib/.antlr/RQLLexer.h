
// Generated from RQL.g4 by ANTLR 4.13.1

#pragma once


#include "antlr4-runtime.h"




class  RQLLexer : public antlr4::Lexer {
public:
  enum {
    T__0 = 1, T__1 = 2, T__2 = 3, T__3 = 4, BYTE_T = 5, STRING_T = 6, UNSIGNED_T = 7, 
    INTEGER_T = 8, FLOAT_T = 9, DOUBLE_T = 10, RATIONAL_T = 11, SELECT = 12, 
    STREAM = 13, FROM = 14, DECLARE = 15, RETENTION = 16, FILE = 17, BINFILE = 18, 
    TEXTFILE = 19, DEVICE = 20, STORAGE = 21, ROTATION = 22, SUBSTRAT = 23, 
    RULE = 24, DISPOSABLE = 25, ONESHOT = 26, LOOP = 27, HOLD = 28, TIMEOUT = 29, 
    VOLATILE = 30, PERSISTENT = 31, DEFAULT = 32, LET = 33, VAR = 34, ON = 35, 
    WHEN = 36, DUMP = 37, SYSTEM = 38, SET = 39, DO = 40, TO = 41, AND_C = 42, 
    OR_C = 43, NOT_C = 44, MIN = 45, MAX = 46, AVG = 47, SUMC = 48, TYPE_PROFILE = 49, 
    STRING_PROFILE = 50, ID = 51, CONST_REF = 52, STRING = 53, FLOAT = 54, 
    DECIMAL = 55, REAL = 56, IS_EQ = 57, IS_NQ = 58, IS_GR = 59, IS_LS = 60, 
    IS_GE = 61, IS_LE = 62, EXCLAMATION = 63, DOUBLE_BAR = 64, DOT = 65, 
    UNDERLINE = 66, AT = 67, SHARP = 68, AND = 69, MOD = 70, DOLLAR = 71, 
    COMMA = 72, SEMI = 73, COLON = 74, DOUBLE_COLON = 75, STAR = 76, DIVIDE = 77, 
    PLUS = 78, MINUS = 79, BIT_NOT = 80, BIT_OR = 81, BIT_XOR = 82, SPACE = 83, 
    COMMENT = 84, LINE_COMMENT2 = 85
  };

  explicit RQLLexer(antlr4::CharStream *input);

  ~RQLLexer() override;


  std::string getGrammarFileName() const override;

  const std::vector<std::string>& getRuleNames() const override;

  const std::vector<std::string>& getChannelNames() const override;

  const std::vector<std::string>& getModeNames() const override;

  const antlr4::dfa::Vocabulary& getVocabulary() const override;

  antlr4::atn::SerializedATNView getSerializedATN() const override;

  const antlr4::atn::ATN& getATN() const override;

  // By default the static state used to implement the lexer is lazily initialized during the first
  // call to the constructor. You can call this function if you wish to initialize the static state
  // ahead of time.
  static void initialize();

private:

  // Individual action functions triggered by action() above.

  // Individual semantic predicate functions triggered by sempred() above.

};

