#pragma once
#include "ICommand.hpp"

/// Polecenie rread na źródle deklarowanym powinno:
/// - [xtrdb.read.history~1] tylko z numerem 0 pobierać następny rekord ze źródła i dopisywać go do historii, a z każdym innym czytać z historii o pojemności cap, bez zmiany jej i liczby rekordów; nieudany odczyt, także read, też ich nie zmienia.
class ReadCmd : public ICommand {
  bool reverse_;

 public:
  explicit ReadCmd(bool reverse) : reverse_(reverse) {}

 private:
  // rread is an alias - suppress duplicate help entry
  [[nodiscard]] std::pair<std::string, std::vector<std::string>> usage() const override {
    if (reverse_) return {};
    return {"read|rread [n]", {"read record from database into payload"}};
  }
  bool execute(CommandContext &ctx) override;
};

class ListCmd : public ICommand {
  bool reverse_;

 public:
  explicit ListCmd(bool reverse) : reverse_(reverse) {}

 private:
  // rlist is an alias - suppress duplicate help entry
  [[nodiscard]] std::pair<std::string, std::vector<std::string>> usage() const override {
    if (reverse_) return {};
    return {"list|rlist [count]", {"print first records"}};
  }
  bool execute(CommandContext &ctx) override;
};

class WriteCmd : public ICommand {
 private:
  [[nodiscard]] std::pair<std::string, std::vector<std::string>> usage() const override;
  bool execute(CommandContext &ctx) override;
};

class DumpCmd : public ICommand {
 private:
  [[nodiscard]] std::pair<std::string, std::vector<std::string>> usage() const override;
  bool execute(CommandContext &ctx) override;
};

class AppendCmd : public ICommand {
 private:
  [[nodiscard]] std::pair<std::string, std::vector<std::string>> usage() const override;
  bool execute(CommandContext &ctx) override;
};

class PurgeCmd : public ICommand {
 private:
  [[nodiscard]] std::pair<std::string, std::vector<std::string>> usage() const override;
  bool execute(CommandContext &ctx) override;
};

class SizeCmd : public ICommand {
 private:
  [[nodiscard]] std::pair<std::string, std::vector<std::string>> usage() const override;
  bool execute(CommandContext &ctx) override;
};

class DescCmd : public ICommand {
  bool compact_;

 public:
  explicit DescCmd(bool compact) : compact_(compact) {}

 private:
  // descc is an alias - suppress duplicate help entry
  [[nodiscard]] std::pair<std::string, std::vector<std::string>> usage() const override {
    if (compact_) return {};
    return {"desc|descc", {"show schema (descc: compact single-line)"}};
  }
  bool execute(CommandContext &ctx) override;
};

class CapCmd : public ICommand {
 private:
  [[nodiscard]] std::pair<std::string, std::vector<std::string>> usage() const override;
  bool execute(CommandContext &ctx) override;
};

/// Polecenie rox powinno:
/// - [xtrdb.rox.flip~1] przełączać usuwanie plików bazy przy jej zamknięciu; każde open zaczyna od wyłączonego, więc pierwsze rox włącza je, a drugie wyłącza.
class RoxCmd : public ICommand {
 private:
  [[nodiscard]] std::pair<std::string, std::vector<std::string>> usage() const override;
  bool execute(CommandContext &ctx) override;
};
