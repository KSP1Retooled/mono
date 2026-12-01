/*
 * test-thread-start-gc.cpp: thread start under a moving collector.
 *
 * Starts threads the way applications do (a closure delegate and a start
 * argument) and checks that each one runs its own delegate with its own
 * argument, and that the strong GC-handle count comes back to where it
 * started. With -DMONO_STRESS_THREAD_START=ON, threads.c can force
 * collections inside the thread-start handshake.
 */

#include "config.h"

#include "metadata/class-internals.h"
#include "metadata/gc-internals.h"
#include "metadata/object-internals.h"

#include <mono/metadata/appdomain.h>
#include <mono/metadata/assembly.h>
#include <mono/metadata/assembly-internals.h>
#include <mono/metadata/mono-gc.h>
#include <mono/metadata/object.h>
#include <mono/metadata/unity-utils.h>
#include <mono/utils/mono-error-internals.h>

#include <gtest/gtest.h>

#include <chrono>
#include <thread>

#include "harness.hpp"

#ifdef MONO_STRESS_THREAD_START
extern "C" int mono_stress_thread_start;
extern "C" gint32 mono_stress_thread_start_collections;
#endif

namespace {

#define TESTPROG "thread-start-gc.exe"

void count_target (gpointer, gpointer user)
{
	++*(size_t *) user;
}

size_t strong_handle_count ()
{
	size_t count = 0;
	mono_unity_stop_gc_world ();
	mono_unity_gc_handles_foreach_get_target (count_target, &count);
	mono_unity_start_gc_world ();
	return count;
}

/*
 * Exited threads release their own handles as they detach, which can trail
 * Thread.Join () by a moment, so give the count a little time to settle.
 */
size_t settled_strong_handle_count (size_t ceiling)
{
	size_t count = 0;
	for (int i = 0; i < 100; ++i) {
		mono_gc_collect (mono_gc_max_generation ());
		count = strong_handle_count ();
		if (count <= ceiling)
			break;
		std::this_thread::sleep_for (std::chrono::milliseconds (20));
	}
	return count;
}

class ThreadStartGC : public ::testing::Test {
protected:
	MonoMethod *run = nullptr;

	void SetUp () override
	{
		MONO_SKIP_WITHOUT_CLASS_LIBRARY ();
		mono::test::init_runtime ();

		MonoDomain *domain = mono_domain_get ();
		MonoAssemblyOpenRequest req;
		mono_assembly_request_prepare_open (
			&req, MONO_ASMCTX_DEFAULT, mono_domain_default_alc (domain));

		MonoImageOpenStatus status;
		MonoAssembly *assembly = mono_assembly_request_open (TESTPROG, &req, &status);
		ASSERT_NE (nullptr, assembly) << "failed loading " TESTPROG;

		ERROR_DECL (error);
		MonoImage *image = mono_assembly_get_image_internal (assembly);
		MonoClass *host = mono_class_from_name_checked (image, "", "ThreadStartGcHost", error);
		mono_error_assert_ok (error);
		ASSERT_NE (nullptr, host);

		run = mono_class_get_method_from_name_checked (host, "Run", 2, 0, error);
		mono_error_assert_ok (error);
		ASSERT_NE (nullptr, run);
	}

	/* Threads that ran with the right delegate and argument, or -mismatches. */
	int start_threads (int count, int loops)
	{
		ERROR_DECL (error);
		gint32 c = count, l = loops;
		void *args [] = { &c, &l };
		MonoObject *result = mono_runtime_invoke_checked (run, nullptr, args, error);
		mono_error_assert_ok (error);
		return *(gint32 *) mono_object_unbox_internal (result);
	}
};

TEST_F (ThreadStartGC, StartsWithTheRightDelegateAndArgument)
{
	EXPECT_EQ (2000, start_threads (2000, 8));
}

TEST_F (ThreadStartGC, HandlesComeBackToBaseline)
{
	/* Warm up: the first starts create lazily initialised runtime state. */
	ASSERT_EQ (64, start_threads (64, 4));
	size_t baseline = settled_strong_handle_count (0);

	ASSERT_EQ (4000, start_threads (4000, 8));

	size_t after = settled_strong_handle_count (baseline);
	EXPECT_LE (after, baseline) << "thread starts leaked " << (after - baseline) << " strong GC handles";
}

} // namespace
