// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include <gtest/gtest.h>
#include "config.hpp"

TEST(PromiseTests, Placeholder) {
    EXPECT_TRUE(true);
}

// =============================================================================
// Microtask checkpoints and the run limits
//
// A script or a job that runs past its limit is one stopped task, as a slow
// script the user interrupts is in other browsers: what was queued before
// still runs. The limits here count instructions, so nothing depends on how
// fast the machine is.
// =============================================================================

#include "runtime/execution/Sandbox.h"
#include "runtime/execution/context.hpp"
#include "runtime/execution/global_object.hpp"
#include "runtime/execution/vm.hpp"

#include <string>
#include <vector>

namespace {

using namespace Zepra::Runtime;

class MicrotaskLimits : public ::testing::Test {
protected:
    MicrotaskLimits() : context_(&vm_) {
        global_ = new GlobalObject(&context_);
        global_->initialize();
        global_->installInto(vm_);
        vm_.setErrorReporter([this](const std::string& message, const Value&) { reported_.push_back(message); });
        run("var log = []; function spin() { for (;;) {} }");
    }

    ExecutionResult execute(const std::string& source, ResourceMonitor* monitor = nullptr) {
        void* chunk = vm_.compile(source, "microtask_limits_test");
        EXPECT_NE(chunk, nullptr) << source;
        if (!chunk) return {};
        vm_.setSandbox(monitor);
        ExecutionResult result = vm_.execute(static_cast<const Zepra::Bytecode::BytecodeChunk*>(chunk));
        vm_.setSandbox(nullptr);
        return result;
    }

    // Runs `source` without limits and gives the global `r` as a string
    std::string run(const std::string& source) {
        ExecutionResult result = execute("var r;\n" + source);
        EXPECT_EQ(result.status, ExecutionResult::Status::Success) << result.error << "\n" << source;
        return vm_.getGlobal("r").toString();
    }

    static ExecutionLimits instructions(uint64_t count) {
        ExecutionLimits limits;
        limits.maxInstructions = count;
        limits.maxExecutionTime = std::chrono::milliseconds(0);  // no time limit
        limits.maxMemoryGrowthBytes = 0;
        return limits;
    }

    VM vm_{nullptr};
    Context context_;
    GlobalObject* global_ = nullptr;
    std::vector<std::string> reported_;
};

} // namespace

TEST_F(MicrotaskLimits, JobsQueuedByAStoppedScriptStillRun) {
    ResourceMonitor monitor(instructions(200000));
    ExecutionResult result = execute(
        "Promise.resolve(1).then(function (v) { log.push('then' + v); });"
        "queueMicrotask(function () { log.push('microtask'); });"
        "(async function () { await null; log.push('async'); })();"
        "spin(); log.push('not reached');",
        &monitor);
    EXPECT_EQ(result.status, ExecutionResult::Status::Error);
    EXPECT_EQ(result.error, "Execution limit exceeded");
    EXPECT_FALSE(vm_.hasPendingJobs());
    EXPECT_EQ(run("r = log.join();"), "then1,microtask,async");
}

TEST_F(MicrotaskLimits, AStoppedScriptDoesNotStopTheNextCheckpoint) {
    ResourceMonitor monitor(instructions(200000));
    EXPECT_EQ(execute("spin();", &monitor).status, ExecutionResult::Status::Error);
    // What the host queues afterwards (a promise it settles) runs at the next checkpoint
    vm_.enqueueJob([this] { vm_.setGlobal("fromHost", Value::number(7)); });
    vm_.runMicrotasks();
    EXPECT_EQ(run("r = String(fromHost);"), "7");
    EXPECT_EQ(run("Promise.resolve().then(function () { log.push('later'); }); r = 1;"), "1");
    EXPECT_EQ(run("r = log.join();"), "later");
}

TEST_F(MicrotaskLimits, TheCheckpointIsNotChargedForTheScriptBeforeIt) {
    // How many instructions one pass of the loop takes
    const char* loop = "function work() { var n = 0; for (var i = 0; i < 20000; i++) n += i; return n; }";
    run(loop);
    ResourceMonitor measure(instructions(0));
    ASSERT_EQ(execute("work();", &measure).status, ExecutionResult::Status::Success);
    const uint64_t one = measure.instructionCount();
    ASSERT_GT(one, 8192u);
    // The script and its job each fit the limit; together they would not
    ResourceMonitor monitor(instructions(one + one / 2));
    ExecutionResult result = execute(
        "Promise.resolve().then(function () { work(); log.push('job done'); }); work(); log.push('script done');",
        &monitor);
    EXPECT_EQ(result.status, ExecutionResult::Status::Success) << result.error;
    EXPECT_EQ(run("r = log.join();"), "script done,job done");
    EXPECT_TRUE(reported_.empty());
}

TEST_F(MicrotaskLimits, AJobPastItsLimitIsStoppedAndTheJobsBehindItRun) {
    ResourceMonitor monitor(instructions(200000));
    ExecutionResult result = execute(
        "queueMicrotask(function () { log.push('slow'); spin(); log.push('not reached'); });"
        "queueMicrotask(function () { log.push('behind'); });"
        "Promise.resolve().then(function () { log.push('then'); });",
        &monitor);
    EXPECT_EQ(result.status, ExecutionResult::Status::Success) << result.error;
    EXPECT_EQ(run("r = log.join();"), "slow,behind,then");
    ASSERT_EQ(reported_.size(), 1u);
    EXPECT_NE(reported_[0].find("Execution limit exceeded"), std::string::npos);
}

TEST_F(MicrotaskLimits, AQueueThatDoesNotEndIsDiscarded) {
    // A second job past the limit in one checkpoint: the queue goes
    ResourceMonitor monitor(instructions(200000));
    ExecutionResult result = execute(
        "queueMicrotask(spin); queueMicrotask(spin); queueMicrotask(function () { log.push('never'); });", &monitor);
    EXPECT_EQ(result.status, ExecutionResult::Status::Error);
    EXPECT_FALSE(vm_.hasPendingJobs());
    // An endless chain of short jobs too, and it does not come back
    // (the instructions of such jobs are too few each to be counted, so the
    // time limit is what ends it)
    ExecutionLimits brief = instructions(0);
    brief.maxExecutionTime = std::chrono::milliseconds(100);
    ResourceMonitor chainMonitor(brief);
    result = execute("var n = 0; function chain() { n++; queueMicrotask(chain); } chain();", &chainMonitor);
    EXPECT_EQ(result.status, ExecutionResult::Status::Error);
    EXPECT_FALSE(vm_.hasPendingJobs());
    EXPECT_EQ(run("var before = n; r = String(before > 100);"), "true");
    EXPECT_EQ(run("r = [n === before, log.join()].join('|');"), "true|");
    // The page goes on afterwards
    EXPECT_EQ(run("Promise.resolve().then(function () { log.push('alive'); }); r = 1;"), "1");
    EXPECT_EQ(run("r = log.join();"), "alive");
}
