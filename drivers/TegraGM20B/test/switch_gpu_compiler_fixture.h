// SPDX-License-Identifier: MIT
#pragma once
#include <gtest/gtest.h>

#include <cstdint>
#include <string>

#include "SwitchGpuCompilerScope.h"
#include "SwitchGpuShaderCompiler.h"
#include "SwitchGpuShaderCompilerQueue.h"
#include "TegraGM20BCompilerABI.h"
#include "switch_gpu_async_rights_stubs.h"

extern "C" int proc_selfpid(void)
{
	return 448;
}

TegraGM20BAbiCompilerScope gAskingScope = {TegraGM20BCompilerScopeFile, 24, {0xc5}};

void switch_gpu_compiler_scope(TegraGM20BAbiCompilerScope &out)
{
	out = gAskingScope;
}

namespace switch_compiler_fixture
{
using switch_gpu_compiler::gBroker;

constexpr uint64_t kStack = 0xc7fe25c8f16ed0bfull;
inline host_task gClientTask = {false}, gCompilerTask = {true};

inline IOReturn asyncCall(const void *owner, mach_port_t port, uint32_t method, const void *in,
			  uint32_t inSize, uint32_t outSize = 0,
			  uint32_t referenceCount = kOSAsyncRef64Count)
{
	gRights.make(port);
	io_user_reference_t reference[kOSAsyncRef64Count] = {port | kIOUCAsync64Flag, 0x1000,
							     0x2000};
	IOExternalMethodArguments arguments = {};
	arguments.asyncReference = reference;
	arguments.asyncReferenceCount = referenceCount;
	arguments.asyncWakePort = port;
	SwitchGpuAsyncReference held(&arguments);
	uint8_t out[64] = {};
	const IOReturn result = held.settle(
		switch_gpu_compiler_call(owner, &gClientTask, method, in, inSize,
					 outSize ? out : nullptr, outSize, &arguments, held));
	if (result != kIOReturnSuccess)
		gRights.release(port);
	return result;
}

inline IOReturn syncCall(const void *owner, task_t task, uint32_t method, const void *in,
			 uint32_t inSize, void *out, uint32_t outSize)
{
	IOExternalMethodArguments arguments = {};
	SwitchGpuAsyncReference held(&arguments);
	return held.settle(switch_gpu_compiler_call(owner, task, method, in, inSize, out, outSize,
						    &arguments, held));
}

class CompilerBrokerTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		gRights.reset();
		gTurnstiles.reset();
		gMemoryStats.reset();
		gCurrentThread = &gDefaultThread;
		IOLock *lock = switch_gpu_compiler::brokerLock();
		ASSERT_NE(lock, nullptr);
		ASSERT_EQ(gBroker.requests, nullptr);
		OSSafeReleaseNULL(gBroker.store);
		gBroker = {};
		gBroker.lock = lock;
	}

	void TearDown() override
	{
		for (const void *owner : {kClientA, kClientB, kCompiler, kCompiler2})
			switch_gpu_compiler_close(owner);
		OSSafeReleaseNULL(gBroker.store);
		EXPECT_EQ(gBroker.requests, nullptr);
		EXPECT_EQ(gBroker.libraries, nullptr);
		EXPECT_EQ(gBroker.libraryMaps, nullptr);
		EXPECT_EQ(gBroker.libraryBytesTotal, 0u);
		EXPECT_EQ(gMemoryStats.liveMaps, 0) << "a library mapping was leaked";
		EXPECT_EQ(gMemoryStats.liveDescriptors, 0) << "a descriptor was leaked";
		EXPECT_EQ(gRights.underflows, 0u) << "a send right was released twice";
		EXPECT_EQ(gRights.orphanSends, 0u)
			<< "an answer went to a port the kernel held no right to";
		EXPECT_EQ(gRights.held(), 0) << "a send right was never released";
		EXPECT_EQ(gTurnstiles.underflows, 0u) << "a thread reference was released twice";
		EXPECT_EQ(gTurnstiles.held(), 0) << "a thread reference was leaked";
	}

	void registerCompilerAs(const void *compiler, bool restarts = true)
	{
		const TegraGM20BAbiCompilerRegister in = {
			0x4000, 0x4000, kStack,
			restarts ? uint32_t(TegraGM20BCompilerRestarts) : 0u, 0};
		TegraGM20BAbiCompilerRegisterReply reply = {};
		ASSERT_EQ(syncCall(compiler, &gCompilerTask, TegraGM20BMethodCompilerRegister, &in,
				   sizeof in, &reply, sizeof reply),
			  kIOReturnSuccess);
	}

	void registerCompiler(bool restarts = true)
	{
		registerCompilerAs(kCompiler, restarts);
	}

	TegraGM20BAbiCompile makeCompile(uint64_t cookie,
					 uint32_t flags = TegraGM20BCompileWaited) const
	{
		return {uint64_t(uintptr_t(request_.data())),
			request_.size(),
			cookie,
			kStack,
			0,
			flags};
	}

	IOReturn compile(const void *owner, mach_port_t port, uint64_t cookie, uint32_t outSize = 0,
			 uint32_t referenceCount = kOSAsyncRef64Count,
			 uint32_t flags = TegraGM20BCompileWaited)
	{
		const auto in = makeCompile(cookie, flags);
		return asyncCall(owner, port, TegraGM20BMethodCompile, &in, sizeof in, outSize,
				 referenceCount);
	}

	IOReturn serve(const void *owner, task_t task, uint64_t id, uint32_t slot,
		       uint32_t flags = 0)
	{
		const TegraGM20BAbiCompilerServe in = {id, slot, flags};
		return syncCall(owner, task, TegraGM20BMethodCompilerServe, &in, sizeof in, nullptr,
				0);
	}

	IOReturn compileWait(const void *owner, uint64_t cookie, uint32_t flags = 0)
	{
		const TegraGM20BAbiCompileWait in = {cookie, flags, 0};
		return syncCall(owner, &gClientTask, TegraGM20BMethodCompileWait, &in, sizeof in,
				nullptr, 0);
	}

	static inline const void *const kClientA = reinterpret_cast<const void *>(0xa0);
	static inline const void *const kClientB = reinterpret_cast<const void *>(0xb0);
	static inline const void *const kCompiler = reinterpret_cast<const void *>(0xc0);
	static inline const void *const kCompiler2 = reinterpret_cast<const void *>(0xc1);
	static constexpr mach_port_t kPortA = 0x1230, kPortB = 0x4560;
	std::string request_ = std::string(256, 'r');
};
}  // namespace switch_compiler_fixture
