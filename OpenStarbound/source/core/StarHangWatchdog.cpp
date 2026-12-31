#include "StarHangWatchdog.hpp"
#include "StarLogging.hpp"
#include "StarThread.hpp"
#include "StarTime.hpp"

#include <atomic>
#include <thread>

namespace Star {

namespace {
  std::atomic<char const*> s_stage{"none"};
  std::atomic<uint64_t> s_progress{0};
  std::atomic<int32_t> s_entityId{0};
  std::atomic<char const*> s_entityType{""};
  std::atomic<bool> s_inWorld{false};
  std::atomic<bool> s_cinematicActive{false};

  Mutex s_detailMutex;
  std::string s_detail;

  std::atomic<bool> s_running{false};
  std::thread::id s_watchedThread;
  Mutex s_controlMutex;
  ThreadFunction<void> s_thread;

  bool onWatchedThread() {
    return s_running.load() && std::this_thread::get_id() == s_watchedThread;
  }

  void logStatus(char const* prefix, double stuckFor) {
    int32_t entityId = s_entityId.load();
    String entity = entityId != 0 ? strf("{} {}", s_entityType.load(), entityId) : String("none");
    std::string detail;
    {
      MutexLocker locker(s_detailMutex);
      detail = s_detail;
    }
    Logger::warn("HangWatchdog: {} for {:.1f}s, stage '{}', detail '{}', entity {}, inWorld {}, cinematic {}",
        prefix, stuckFor, s_stage.load(), detail, entity, s_inWorld.load(), s_cinematicActive.load());

    String values;
    for (auto const& pair : LogMap::getValues()) {
      if (!values.empty())
        values.append(", ");
      values.append(strf("{}={}", pair.first, pair.second));
    }
    if (!values.empty())
      Logger::warn("HangWatchdog: LogMap {}", values);
  }

  void watchMain(double stuckSeconds, double repeatSeconds) {
    uint64_t lastProgress = s_progress.load();
    double lastChange = Time::monotonicTime();
    double nextReport = stuckSeconds;
    bool stuck = false;

    while (s_running.load()) {
      Thread::sleep(250);

      double now = Time::monotonicTime();
      uint64_t progress = s_progress.load();
      if (progress != lastProgress) {
        if (stuck)
          Logger::warn("HangWatchdog: main thread resumed after {:.1f}s, now in stage '{}'", now - lastChange, s_stage.load());
        lastProgress = progress;
        lastChange = now;
        nextReport = stuckSeconds;
        stuck = false;
        continue;
      }

      double stuckFor = now - lastChange;
      if (stuckFor >= nextReport) {
        logStatus(stuck ? "main thread still stuck" : "main thread stuck", stuckFor);
        stuck = true;
        nextReport = stuckFor + repeatSeconds;
      }
    }
  }
}

void HangWatchdog::start(double stuckSeconds, double repeatSeconds) {
  MutexLocker locker(s_controlMutex);
  if (s_running.load())
    return;

  s_watchedThread = std::this_thread::get_id();
  s_progress = 0;
  s_running = true;
  s_thread = Thread::invoke("HangWatchdog", [stuckSeconds, repeatSeconds]() {
    watchMain(stuckSeconds, repeatSeconds);
  });
  Logger::info("HangWatchdog: watching main thread (report after {}s, repeat every {}s)", stuckSeconds, repeatSeconds);
}

void HangWatchdog::stop() {
  MutexLocker locker(s_controlMutex);
  if (!s_running.load())
    return;
  s_running = false;
  s_thread.finish();
}

void HangWatchdog::stage(char const* name) {
  if (!onWatchedThread())
    return;
  s_stage.store(name, std::memory_order_relaxed);
  s_progress.fetch_add(1, std::memory_order_relaxed);
}

char const* HangWatchdog::currentStage() {
  return s_stage.load(std::memory_order_relaxed);
}

void HangWatchdog::setEntity(int32_t entityId, char const* typeName) {
  if (!onWatchedThread())
    return;
  s_entityType.store(typeName, std::memory_order_relaxed);
  s_entityId.store(entityId, std::memory_order_relaxed);
}

void HangWatchdog::setDetail(std::string detail) {
  if (!onWatchedThread())
    return;
  MutexLocker locker(s_detailMutex);
  s_detail = std::move(detail);
}

void HangWatchdog::setFlags(bool inWorld, bool cinematicActive) {
  if (!onWatchedThread())
    return;
  s_inWorld.store(inWorld, std::memory_order_relaxed);
  s_cinematicActive.store(cinematicActive, std::memory_order_relaxed);
}

HangStage::HangStage(char const* name) : m_previous(HangWatchdog::currentStage()) {
  HangWatchdog::stage(name);
}

HangStage::~HangStage() {
  HangWatchdog::stage(m_previous);
}

}
