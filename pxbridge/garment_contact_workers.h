#pragma once

#include <condition_variable>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace garment {

class ContactWorkers {
  int count_, generation_ = 0, pending_ = 0, size_ = 0;
  bool stop_ = false;
  std::mutex mutex_;
  std::condition_variable start_, finished_;
  std::function<void(int, int, int)> task_;
  std::exception_ptr error_;
  std::vector<std::thread> workers_;

 public:
  explicit ContactWorkers(int count) : count_(count) {
    try {
      for (int id = 1; id < count_; ++id)
        workers_.emplace_back([&, id] {
          int seen = 0;
          for (;;) {
            std::unique_lock<std::mutex> lock(mutex_);
            start_.wait(lock, [&] { return stop_ || generation_ != seen; });
            if (stop_) return;
            seen = generation_;
            auto task = task_;
            const int size = size_;
            lock.unlock();
            try {
              task(size * id / count_, size * (id + 1) / count_, id);
            } catch (...) {
              std::lock_guard<std::mutex> guard(mutex_);
              if (!error_) error_ = std::current_exception();
            }
            lock.lock();
            if (--pending_ == 0) finished_.notify_one();
          }
        });
    } catch (...) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
      }
      start_.notify_all();
      for (auto& worker : workers_) worker.join();
      throw;
    }
  }
  ~ContactWorkers() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stop_ = true;
    }
    start_.notify_all();
    for (auto& worker : workers_) worker.join();
  }
  void run(int size, const std::function<void(int, int, int)>& task) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      task_ = task;
      size_ = size;
      pending_ = count_ - 1;
      error_ = nullptr;
      ++generation_;
    }
    start_.notify_all();
    try {
      task(0, size / count_, 0);
    } catch (...) {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!error_) error_ = std::current_exception();
    }
    std::unique_lock<std::mutex> lock(mutex_);
    finished_.wait(lock, [&] { return pending_ == 0; });
    if (error_) std::rethrow_exception(error_);
  }
};

}  // namespace garment
