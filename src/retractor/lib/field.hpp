#pragma once

#include <list>
#include <string>

#include "rdb/descriptor.hpp"
#include "token.hpp"

/// Obiekt klasy field powinien:
/// - [field.field.1~1] przechowywać definicję pola rField oraz program wyliczający wartość pola jako listę tokenów.
/// - [field.field.2~1] przy konstrukcji z pojedynczym tokenem tworzyć program złożony z tego tokenu, a przy konstrukcji z listą tokenów przejmować listę bez zmiany kolejności.
/// - [field.field.3~1] przez getFirstFieldToken zwracać pierwszy token programu, a wywołanie przy pustym programie traktować jako naruszenie niezmiennika (RDB_ASSERT).
/// - [field.field.4~1] wypisywać pole w postaci diagnostycznej FLD/name:<nazwa>,type:<kod typu>,prog:<tokeny rozdzielone przecinkami>.
struct field {
  std::list<token> lProgram;

  rdb::rField field_;

  /// Nazwa tego pola w wydaniu 0.1.18, gdy byla inna (#738). Dziedzicza ja kopie schematu i zywy plan, bo
  /// zapytanie ad hoc odwoluje sie do strumieni skompilowanych wczesniej. Czyta ja tylko
  /// compiler::checkFieldNames(); zniknie razem z ostrzezeniem w nastepnym wydaniu.
  std::string legacyName;

  explicit field(rdb::rField field_, const token &lToken);
  explicit field(rdb::rField field_, std::list<token> lProgram);

  token getFirstFieldToken();

  friend std::ostream &operator<<(std::ostream &os, const rdb::descFld &s);
  friend std::ostream &operator<<(std::ostream &os, const field &s);
};
