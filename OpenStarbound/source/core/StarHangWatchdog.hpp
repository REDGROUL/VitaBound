#pragma once

#include <cstdint>
#include <string>

namespace Star {

// Diagnostic watchdog for the main thread.  The main thread marks what it is
// doing with HangWatchdog::stage() / HangStage, and a background thread logs
// the last stage when the main thread makes no progress for a while.
//
// Stage names must be string literals (or otherwise live forever).  Marks made
// from any thread other than the one that called start() are ignored, so
// shared code (assets, world client) can be marked safely.
namespace HangWatchdog {
  // Starts the watchdog thread watching the calling thread.  Logs when no
  // stage change happened for stuckSeconds, then again every repeatSeconds
  // while still stuck.
  void start(double stuckSeconds = 5.0, double repeatSeconds = 15.0);
  void stop();

  // Sets the current stage of the watched thread and counts as progress.
  void stage(char const* name);
  char const* currentStage();

  // Extra context: the entity currently being updated (entityId 0 = none).
  // typeName must live forever (e.g. from EntityTypeNames).
  void setEntity(int32_t entityId, char const* typeName);
  // Free-form detail for the current wait (e.g. the asset being waited on).
  // Only for rare, slow paths: it takes a mutex and copies the string.
  void setDetail(std::string detail);
  // Small status flags reported along with the stage.
  void setFlags(bool inWorld, bool cinematicActive);
}

// Sets a stage for the lifetime of the object and restores the previous one.
class HangStage {
public:
  explicit HangStage(char const* name);
  ~HangStage();

  HangStage(HangStage const&) = delete;
  HangStage& operator=(HangStage const&) = delete;

private:
  char const* m_previous;
};

}
