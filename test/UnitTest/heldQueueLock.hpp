#pragma once

#include <chrono>
#include <condition_variable>
#include <exception>
#include <future>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>

#include <boost/interprocess/ipc/message_queue.hpp>
#include <boost/interprocess/mapped_region.hpp>
#include <boost/interprocess/shared_memory_object.hpp>

/// Trzyma wewnetrzny muteks kolejki Boosta tak, jak proces zatrzymany w srodku send albo receive
/// (SIGSTOP, Ctrl+Z, debugger): wlasciciel zyje, wiec robust mutex niczego nie zglasza (#732).
/// Wlascicielem jest osobny watek - dla jadra to taki sam wlasciciel jak watek innego procesu.
///
/// Muteks zwalnia release(), destruktor albo limit kMaxHold. Limit jest po to, zeby kod czekajacy
/// na muteks bez konca dal czerwona asercje czasu, a nie zawieszony test.
class HeldQueueLock {
 public:
  static constexpr std::chrono::seconds kMaxHold{6};
  /// Gorna granica czekania dla kodu z limitem zajecia: wyraznie ponizej kMaxHold, z zapasem na valgrinda.
  static constexpr std::chrono::seconds kBounded{4};

  explicit HeldQueueLock(const std::string &queueName) {
    namespace IPC = boost::interprocess;
    std::promise<void> locked;
    auto ready = locked.get_future();
    holder_    = std::jthread([queueName, locked = std::move(locked)](const std::stop_token &stop) mutable {
      try {
        // Uklad naglowka jak w abandonQueueLock (test_ipcServer.cpp): szczegol Boosta.
        using Impl   = IPC::ipcdetail::managed_open_or_create_impl<IPC::shared_memory_object, 0, true, false>;
        using Header = IPC::ipcdetail::mq_hdr_t<IPC::offset_ptr<void>>;
        IPC::shared_memory_object shm(IPC::open_only, queueName.c_str(), IPC::read_write);
        const IPC::mapped_region region(shm, IPC::read_write);
        auto *header =
            reinterpret_cast<Header *>(static_cast<char *>(region.get_address()) + Impl::ManagedOpenOrCreateUserOffset);
        while (!header->m_mutex.try_lock())
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        locked.set_value();
        std::mutex mutex;
        std::condition_variable_any wake;
        std::unique_lock lock(mutex);
        wake.wait_for(lock, stop, kMaxHold, [] { return false; });
        header->m_mutex.unlock();
      } catch (...) {
        locked.set_exception(std::current_exception());
      }
    });
    ready.get();
  }

  void release() {
    holder_.request_stop();
    if (holder_.joinable()) holder_.join();
  }

 private:
  std::jthread holder_;
};
