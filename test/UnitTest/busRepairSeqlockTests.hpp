#pragma once

#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <memory>
#include <string>
#include <thread>

#include <gtest/gtest.h>

// Zawieszenie ma samo wskazac miejsce. CircleCI job 1398 (macOS, 2026-12-23) skonczyl sie limitem
// 60 s ctest bez sladu przyczyny: log silnika idzie do pliku obok binarki, ktorego job nie
// zachowuje. Test oglasza kazda operacje, ktora moze zablokowac; gdy przez kStallLimit nie oglosi
// nastepnej, watek strazniczy wypisuje stan i przerywa proces.
class StallWatch {
 public:
  StallWatch() : watcher_([this, finished = finished_.get_future()] { watch(finished); }) {}
  ~StallWatch() {
    finished_.set_value();
    watcher_.join();
  }
  StallWatch(const StallWatch &)            = delete;
  StallWatch &operator=(const StallWatch &) = delete;

  // segment tylko na czas operacji, w ktorej jest odwzorowany: raport czyta z niego zamek.
  void step(const char *operation, pid_t child = 0, bus::Segment *segment = nullptr) {
    operation_.store(operation);
    child_.store(child);
    segment_.store(segment);
    steps_.fetch_add(1);
  }

 private:
  // Po progu 10 s "still waiting for bus lock" w Impl::acquire, przed limitem 60 s ctest.
  static constexpr std::chrono::seconds kStallLimit{20};

  void watch(const std::future<void> &finished) {
    std::uint64_t seen = steps_.load();
    auto since         = std::chrono::steady_clock::now();
    while (finished.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout) {
      const std::uint64_t current = steps_.load();
      const auto now              = std::chrono::steady_clock::now();
      if (current != seen) {
        seen  = current;
        since = now;
      } else if (now - since >= kStallLimit) {
        reportAndAbort(seen);
      }
    }
  }

  static void printProcess(const char *role, pid_t pid) {
    const osplat::ProcessSnapshot entry = osplat::inspectProcess(pid);
    std::fprintf(stderr, "  %s: pid %d, found %d, zombie %d, unreadable %d, start %llu\n", role, static_cast<int>(pid),
                 entry.found, entry.zombie, entry.unreadable, static_cast<unsigned long long>(entry.startTime));
  }

  [[noreturn]] void reportAndAbort(std::uint64_t steps) const {
    std::fprintf(stderr, "BusRepairSeqlock: brak postepu od %lld s, operacja: %s (krok %llu)\n",
                 static_cast<long long>(kStallLimit.count()), operation_.load(), static_cast<unsigned long long>(steps));
    printProcess("proces testu", getpid());
    const pid_t child = child_.load();
    if (child > 0) printProcess("potomek", child);
    if (bus::Segment *segment = segment_.load(); segment != nullptr) {
#if !RDB_HAS_ROBUST_MUTEX
      const auto owner = std::atomic_ref<std::uint64_t>(segment->mutex.owner).load();
      std::fprintf(stderr, "  slowo zamka: pid %u, znacznik startu %u (zera = wolny)\n", static_cast<unsigned>(owner >> 32),
                   static_cast<unsigned>(owner));
      printProcess("wlasciciel zamka", static_cast<pid_t>(owner >> 32));
#endif
      std::fprintf(stderr, "  seq ostatniego slotu: %u\n",
                   std::atomic_ref<std::uint32_t>(segment->slots[bus::kMaxSlots - 1].seq).load());
    }
    if (child > 0) kill(child, SIGKILL);
    std::abort();
  }

  std::atomic<const char *> operation_{"przygotowanie testu"};
  std::atomic<pid_t> child_{0};
  std::atomic<bus::Segment *> segment_{nullptr};
  std::atomic<std::uint64_t> steps_{0};
  std::promise<void> finished_;
  std::thread watcher_;  // ostatni: startuje, gdy pozostale pola juz istnieja
};

// Regresje X-03 (#282): naprawa slotu po smierci wlasciciela zamka ma trzymac dyscypline
// seqlocka. Dolaczane po bus.cpp, wiec siegaja do snapshot() i ukladu Slot bez haka
// w produkcji; dwie binarki pokrywaja natywny zamek i galaz fallback.
class BusRepairSeqlock : public ::testing::Test {
 protected:
  static constexpr std::uint32_t kVictim = bus::kMaxSlots - 1;
  const std::string name                 = "rdb_repair_seqlock_" + std::to_string(getpid());
  const std::unique_ptr<bus::Slot> zero  = std::make_unique<bus::Slot>();
  StallWatch watch;

  void TearDown() override {
    const std::string path = bus::presencePath(name);
    const int fd           = lockfile::claimAbandoned(path);
    if (fd != -1) {
      IPC::shared_memory_object::remove(name.c_str());
      lockfile::removeAndRelease(path, fd);
    }
  }

  // Potomek bierze zamek magistrali, zaczyna zapis slotu kVictim, wypelnia cala jego tresc
  // wzorcem i ginie bez unlock - pisarz przerwany w polowie zapisu. Ginie od SIGKILL z rodzica,
  // nie od _exit: pod Valgrindem _exit potomka procesu wielowatkowego robi kontrole wyciekow,
  // widzi stos watku czytelnika jako "possibly lost" i konczy sie kodem --error-exitcode.
  //
  // Potomek czeka na SIGKILL w pause(), a nie zatrzymany przez SIGSTOP. Wedlug zrodel Darwina
  // (xnu-12377.121.6, psignal_internal i thread_apc_ast) SIGKILL nie wznawia zatrzymanego
  // zadania, tylko przerywa sen watku; watek, ktory dopiero zasypia po SIGSTOP, kasuje to
  // przerwanie i spi dalej, a waitpid rodzica czeka bez konca. To wniosek z kodu jadra i
  // najbardziej prawdopodobna przyczyna zawieszenia z joba 1398, nie zaobserwowany przebieg.
  void dieMidWrite(bus::Segment *segment) {
    int ready[2];
    ASSERT_EQ(pipe(ready), 0);
    watch.step("fork");
    const pid_t child = fork();
    if (child == 0) {
#if RDB_HAS_ROBUST_MUTEX
      if (pthread_mutex_lock(&segment->mutex) != 0) _exit(2);
#else
      const auto pid   = static_cast<std::uint32_t>(getpid());
      const auto start = bus::processStartTime(pid);
      std::atomic_ref<std::uint64_t>(segment->mutex.owner).store((std::uint64_t(pid) << 32) | std::uint32_t(start));
#endif
      bus::Slot &slot = segment->slots[kVictim];
      bus::beginWrite(slot);
      std::memset(reinterpret_cast<char *>(&slot) + sizeof(slot.seq), 0xAB, sizeof(bus::Slot) - sizeof(slot.seq));
      if (write(ready[1], "x", 1) != 1) _exit(3);
      for (;;)
        pause();  // tu rodzic zabija potomka
    }
    close(ready[1]);
    watch.step("czekanie, az potomek przerwie zapis", child);
    char mark           = 0;
    const ssize_t marks = child == -1 ? -1 : read(ready[0], &mark, 1);
    close(ready[0]);
    ASSERT_NE(child, -1);

    watch.step("waitpid po SIGKILL", child);
    int status = 0;
    ASSERT_EQ(kill(child, SIGKILL), 0);
    ASSERT_EQ(waitpid(child, &status, 0), child);
    watch.step("po smierci potomka");
    ASSERT_EQ(marks, 1) << "potomek zginal przed przerwaniem zapisu, status " << status;
    ASSERT_TRUE(WIFSIGNALED(status));
    ASSERT_EQ(WTERMSIG(status), SIGKILL);
  }

  bool contentIsZero(const bus::Slot &slot) const {
    const auto *bytes = reinterpret_cast<const char *>(&slot);
    return std::memcmp(bytes + sizeof(slot.seq), reinterpret_cast<const char *>(zero.get()) + sizeof(slot.seq),
                       sizeof(bus::Slot) - sizeof(slot.seq)) == 0;
  }
};

// Czytelnik zapamietal parzyste `before` przed smiercia pisarza i skopiowal tresc w trakcie
// jego zapisu. snapshot() przyjmie te kopie, jesli po naprawie zobaczy znowu `before`, wiec
// naprawa nie moze cofnac licznika - musi opublikowac nowa parzysta wartosc.
TEST_F(BusRepairSeqlock, RepairPublishesFreshEvenSequence) {
  // covers: bus.bus.13~1
  bus::Bus candidate(name);
  ASSERT_TRUE(candidate.attached());
  IPC::shared_memory_object object(IPC::open_only, name.c_str(), IPC::read_write);
  IPC::mapped_region mapping(object, IPC::read_write);
  auto *segment       = static_cast<bus::Segment *>(mapping.get_address());
  bus::Slot &victim   = segment->slots[kVictim];
  const auto sequence = [&victim] { return std::atomic_ref<std::uint32_t>(victim.seq).load(std::memory_order_acquire); };

  const std::uint32_t before = sequence();
  ASSERT_EQ(before & 1U, 0U);
  dieMidWrite(segment);
  ASSERT_EQ(sequence() & 1U, 1U);

  watch.step("Bus::claim", 0, segment);
  ASSERT_EQ(candidate.claim({.name = "candidate", .streams = {"fresh"}}).status, bus::ClaimStatus::Claimed);
  const std::uint32_t after = sequence();
  EXPECT_EQ(after & 1U, 0U);
  EXPECT_NE(after, before) << "czytelnik z before=" << before << " przyjalby kopie zrobiona w trakcie zapisu";
  EXPECT_TRUE(contentIsZero(victim));
}

// Wszystkie udane migawki slotu naprawianego w kolko musza miec tresc samych zer: przed
// naprawa seq jest nieparzyste, po niej tresc jest wyzerowana. Kopia z bajtem wzorca to
// tresc rozerwana przyjeta przez seqlock. Test statystyczny, ale bez poprawki trafial srednio
// raz na probe (2026-10-03: ~2000 rozerwanych migawek na 2000 prob, obie galezie zamka);
// z poprawka nie moze trafic wcale.
TEST_F(BusRepairSeqlock, ReaderNeverAcceptsTornSlotDuringRepair) {
  using namespace std::chrono_literals;
  constexpr int kMaxTrials = 500;
  constexpr auto kBudget   = 3s;  // pod Valgrindem kazda proba trwa duzo dluzej

  bus::Bus candidate(name);
  ASSERT_TRUE(candidate.attached());
  IPC::shared_memory_object object(IPC::open_only, name.c_str(), IPC::read_write);
  IPC::mapped_region mapping(object, IPC::read_write);
  auto *segment     = static_cast<bus::Segment *>(mapping.get_address());
  bus::Slot &victim = segment->slots[kVictim];

  std::atomic<bool> stop{false};
  std::atomic<std::uint64_t> accepted{0};
  std::atomic<std::uint64_t> torn{0};
  // Watek czytelnika nie alokuje i nie zglasza bledow gtest: fork() w procesie wielowatkowym.
  auto copy = std::make_unique<bus::Slot>();
  std::thread reader([&] {
    while (!stop.load(std::memory_order_relaxed)) {
      if (!bus::snapshot(victim, *copy)) continue;
      accepted.fetch_add(1, std::memory_order_relaxed);
      if (!contentIsZero(*copy)) torn.fetch_add(1, std::memory_order_relaxed);
    }
  });

  int trials          = 0;
  const auto deadline = std::chrono::steady_clock::now() + kBudget;
  while (trials < kMaxTrials && std::chrono::steady_clock::now() < deadline && !HasFailure()) {
    dieMidWrite(segment);
    // claim() bierze zamek i naprawia slot kVictim; release() oddaje slot na nastepna probe.
    watch.step("Bus::claim", 0, segment);
    EXPECT_EQ(candidate.claim({.name = "candidate", .streams = {"fresh"}}).status, bus::ClaimStatus::Claimed);
    watch.step("Bus::release", 0, segment);
    candidate.release();
    ++trials;
  }
  stop.store(true, std::memory_order_relaxed);
  watch.step("join watku czytelnika");
  reader.join();
  watch.step("koniec testu");

  EXPECT_EQ(torn.load(), 0U) << "rozerwane migawki: " << torn.load() << " z " << accepted.load() << " udanych, prob " << trials;
}
