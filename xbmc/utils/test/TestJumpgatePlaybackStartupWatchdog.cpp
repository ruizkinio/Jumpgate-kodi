/*
 *  Copyright (C) 2026 Team Jumpgate
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "utils/JumpgatePlaybackStartupWatchdog.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include <gtest/gtest.h>

using namespace KODI::JUMPGATE;

namespace
{
JumpgatePlaybackStartupBinding Binding(std::uint64_t generation, std::uint64_t token)
{
  return {17, generation, token, "request-" + std::to_string(generation)};
}

constexpr JumpgatePlaybackStartupThresholds TEST_THRESHOLDS{10, 30, 60};
} // namespace

TEST(TestJumpgatePlaybackReadinessState, PreReadyPauseIsAppliedWhenPlaybackBecomesReady)
{
  CJumpgatePlaybackReadinessState readiness;
  ASSERT_TRUE(readiness.Begin(77));
  EXPECT_TRUE(readiness.Pause(77));
  EXPECT_FALSE(readiness.IsReady(77));

  const auto paused = readiness.MarkReady(77);
  ASSERT_TRUE(paused);
  EXPECT_TRUE(*paused);
  EXPECT_TRUE(readiness.IsReady(77));
}

TEST(TestJumpgatePlaybackReadinessState, ExactPreReadyResumeClearsPause)
{
  CJumpgatePlaybackReadinessState readiness;
  ASSERT_TRUE(readiness.Begin(88));
  ASSERT_TRUE(readiness.Pause(88));
  EXPECT_FALSE(readiness.Resume(87));
  EXPECT_TRUE(readiness.Resume(88));

  const auto paused = readiness.MarkReady(88);
  ASSERT_TRUE(paused);
  EXPECT_FALSE(*paused);
  readiness.Terminal(87);
  EXPECT_TRUE(readiness.IsReady(88));
  readiness.Terminal(88);
  EXPECT_FALSE(readiness.IsReady(88));
}

TEST(TestJumpgatePlaybackReadinessState, ReplacementRejectsStalePauseAndTerminal)
{
  CJumpgatePlaybackReadinessState readiness;
  ASSERT_TRUE(readiness.Begin(90));
  ASSERT_TRUE(readiness.Pause(90));
  ASSERT_TRUE(readiness.Begin(91));

  EXPECT_FALSE(readiness.Pause(90));
  EXPECT_TRUE(readiness.Pause(91));
  EXPECT_FALSE(readiness.Pause(91));
  readiness.Terminal(90);
  const auto paused = readiness.MarkReady(91);
  ASSERT_TRUE(paused);
  EXPECT_TRUE(*paused);
  EXPECT_TRUE(readiness.Resume(91));
  EXPECT_FALSE(readiness.Resume(91));
}

TEST(TestJumpgatePlaybackStartupWake, PublishesUntilCancellationAndThenStops)
{
  using namespace std::chrono_literals;

  CJumpgatePlaybackStartupWake wake{88};
  std::atomic<unsigned int> publications{0};
  std::mutex publicationMutex;
  std::condition_variable publicationCondition;
  std::thread worker(
      [&]
      {
        wake.Run(0ms, 1ms, 1s,
                 [&]
                 {
                   publications.fetch_add(1, std::memory_order_relaxed);
                   publicationCondition.notify_all();
                 });
      });

  {
    std::unique_lock lock(publicationMutex);
    EXPECT_TRUE(publicationCondition.wait_for(
        lock, 1s, [&] { return publications.load(std::memory_order_relaxed) >= 4; }));
  }
  wake.Cancel();
  worker.join();

  const unsigned int stoppedAt = publications.load(std::memory_order_relaxed);
  std::this_thread::sleep_for(5ms);
  EXPECT_GE(stoppedAt, 4U);
  EXPECT_EQ(publications.load(std::memory_order_relaxed), stoppedAt);
  EXPECT_TRUE(wake.WaitUntilFinished(0ms));
}

TEST(TestJumpgatePlaybackStartupWake, CancellationWaitsForInFlightPublication)
{
  using namespace std::chrono_literals;

  CJumpgatePlaybackStartupWake wake{99};
  std::mutex publicationMutex;
  std::condition_variable publicationCondition;
  bool enteredPublication = false;
  bool releasePublication = false;
  std::atomic<bool> cancelReturned{false};
  std::thread worker(
      [&]
      {
        wake.Run(0ms, 1ms, 1s,
                 [&]
                 {
                   std::unique_lock lock(publicationMutex);
                   enteredPublication = true;
                   publicationCondition.notify_all();
                   publicationCondition.wait(lock, [&] { return releasePublication; });
                 });
      });

  bool publicationObserved = false;
  {
    std::unique_lock lock(publicationMutex);
    publicationObserved =
        publicationCondition.wait_for(lock, 1s, [&] { return enteredPublication; });
  }
  if (!publicationObserved)
  {
    wake.Cancel();
    worker.join();
    FAIL() << "startup wake did not publish";
    return;
  }

  std::thread canceller(
      [&]
      {
        wake.Cancel();
        cancelReturned.store(true, std::memory_order_release);
      });
  std::this_thread::sleep_for(20ms);
  EXPECT_FALSE(cancelReturned.load(std::memory_order_acquire));

  {
    std::lock_guard lock(publicationMutex);
    releasePublication = true;
  }
  publicationCondition.notify_all();
  canceller.join();
  worker.join();
  EXPECT_TRUE(cancelReturned.load(std::memory_order_acquire));
  EXPECT_TRUE(wake.WaitUntilFinished(0ms));
}

TEST(TestJumpgatePlaybackStartupWake, RejectsInvalidRunParameters)
{
  using namespace std::chrono_literals;

  CJumpgatePlaybackStartupWake wake{0};
  unsigned int publications = 0;
  wake.Run(0ms, 1ms, 1s, [&] { ++publications; });
  EXPECT_EQ(publications, 0U);
  EXPECT_TRUE(wake.WaitUntilFinished(0ms));
}

TEST(TestJumpgatePlaybackStartupWake, PublishesAtDeadlineThenFinishesWithoutCancellation)
{
  using namespace std::chrono_literals;

  CJumpgatePlaybackStartupWake wake{101};
  std::atomic<unsigned int> publications{0};
  const auto started = std::chrono::steady_clock::now();
  wake.Run(50ms, 50ms, 5ms, [&] { publications.fetch_add(1, std::memory_order_relaxed); });
  const auto elapsed = std::chrono::steady_clock::now() - started;

  EXPECT_EQ(publications.load(std::memory_order_relaxed), 1U);
  EXPECT_GE(elapsed, 5ms);
  EXPECT_LT(elapsed, 1s);
  EXPECT_TRUE(wake.WaitUntilFinished(0ms));
}

TEST(TestJumpgatePlaybackStartupWatchdog, EmitsSoftDelayOnceThenRetainsTimeoutUntilAcknowledged)
{
  CJumpgatePlaybackStartupWatchdog watchdog{TEST_THRESHOLDS};
  ASSERT_TRUE(watchdog.Begin(Binding(1, 11), 100));
  EXPECT_FALSE(watchdog.Poll(109));

  const auto delayed = watchdog.Poll(110);
  ASSERT_TRUE(delayed);
  EXPECT_EQ(delayed->type, JumpgatePlaybackStartupSignalType::Delayed);
  EXPECT_EQ(delayed->stage, JumpgatePlaybackStartupStage::Admitted);
  EXPECT_FALSE(watchdog.Poll(111));

  const auto timeout = watchdog.Poll(130);
  ASSERT_TRUE(timeout);
  EXPECT_EQ(timeout->type, JumpgatePlaybackStartupSignalType::TimedOut);
  const auto retry = watchdog.Poll(131);
  ASSERT_TRUE(retry);
  EXPECT_EQ(retry->binding.playbackToken, 11U);
  EXPECT_TRUE(watchdog.AcknowledgeTimeout(timeout->binding));
  EXPECT_FALSE(watchdog.Poll(1000));
}

TEST(TestJumpgatePlaybackStartupWatchdog, ProgressExtendsInactivityButNotAbsoluteDeadline)
{
  CJumpgatePlaybackStartupWatchdog watchdog{TEST_THRESHOLDS};
  ASSERT_TRUE(watchdog.Begin(Binding(2, 22), 100));
  ASSERT_TRUE(watchdog.Advance(22, JumpgatePlaybackStartupStage::Dispatched, 125));
  const auto delayed = watchdog.Poll(154);
  ASSERT_TRUE(delayed);
  EXPECT_EQ(delayed->type, JumpgatePlaybackStartupSignalType::Delayed);
  EXPECT_EQ(delayed->stage, JumpgatePlaybackStartupStage::Dispatched);
  ASSERT_TRUE(watchdog.Advance(22, JumpgatePlaybackStartupStage::CoreOpened, 154));
  EXPECT_FALSE(watchdog.Poll(159));

  const auto timeout = watchdog.Poll(160);
  ASSERT_TRUE(timeout);
  EXPECT_EQ(timeout->type, JumpgatePlaybackStartupSignalType::TimedOut);
  EXPECT_EQ(timeout->stage, JumpgatePlaybackStartupStage::CoreOpened);
}

TEST(TestJumpgatePlaybackStartupWatchdog, ReplacementRejectsEveryStaleMutationAndAcknowledgement)
{
  CJumpgatePlaybackStartupWatchdog watchdog{TEST_THRESHOLDS};
  const auto first = Binding(3, 33);
  const auto replacement = Binding(4, 44);
  ASSERT_TRUE(watchdog.Begin(first, 100));
  ASSERT_TRUE(watchdog.Begin(replacement, 105));

  EXPECT_FALSE(watchdog.Advance(33, JumpgatePlaybackStartupStage::CoreOpened, 106));
  EXPECT_FALSE(watchdog.Complete(33));
  EXPECT_FALSE(watchdog.Cancel(33));
  const auto timeout = watchdog.Poll(135);
  ASSERT_TRUE(timeout);
  EXPECT_EQ(timeout->binding.generation, 4U);
  EXPECT_FALSE(watchdog.AcknowledgeTimeout(first));
  EXPECT_TRUE(watchdog.AcknowledgeTimeout(replacement));
}

TEST(TestJumpgatePlaybackStartupWatchdog, ReadyAndTerminalCancellationSuppressTimeout)
{
  CJumpgatePlaybackStartupWatchdog watchdog{TEST_THRESHOLDS};
  ASSERT_TRUE(watchdog.Begin(Binding(5, 55), 100));
  ASSERT_TRUE(watchdog.Advance(55, JumpgatePlaybackStartupStage::CoreOpened, 110));
  EXPECT_TRUE(watchdog.Complete(55));
  EXPECT_FALSE(watchdog.Poll(1000));

  ASSERT_TRUE(watchdog.Begin(Binding(6, 66), 200));
  EXPECT_TRUE(watchdog.Cancel(66));
  EXPECT_FALSE(watchdog.Poll(1000));
}

TEST(TestJumpgatePlaybackStartupWatchdog, RejectsInvalidOrRegressiveState)
{
  CJumpgatePlaybackStartupWatchdog watchdog{TEST_THRESHOLDS};
  EXPECT_FALSE(watchdog.Begin({}, 0));
  ASSERT_TRUE(watchdog.Begin(Binding(7, 77), 100));
  EXPECT_FALSE(watchdog.Advance(77, JumpgatePlaybackStartupStage::Admitted, 101));
  ASSERT_TRUE(watchdog.Advance(77, JumpgatePlaybackStartupStage::ParserReady, 102));
  EXPECT_FALSE(watchdog.Advance(77, JumpgatePlaybackStartupStage::CoreOpened, 103));
  EXPECT_FALSE(watchdog.Advance(77, JumpgatePlaybackStartupStage::ParserReady, 104));
}
