/*
 * test-thread-start-gc.cpp: thread start under a moving collector.
 *
 * create_thread () hands the new thread its MonoThread wrapper, start
 * delegate and start argument through a malloc'd StartInfo. The new thread
 * reads them before anything pins the wrapper. If StartInfo held raw object
 * pointers, a collection in that window left the thread reading a moved
 * object's forwarding pointer (an access violation in
 * mono_thread_attach_internal). StartInfo holds GC handles instead.
 *
 * Stress: with -DMONO_STRESS_THREAD_START=ON, threads.c forces collections
 * inside the thread-start handshake. The stress cases must still start every
 * thread with the right delegate and argument.
 *
 * Handles: every start allocates up to three handles, freed by whichever side
 * drops the last StartInfo reference. The strong-handle count must come back
 * to where it started.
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

#ifdef HOST_WIN32
/* mono-threads-windows.c and sgen-stw.c: suspend counters. */
extern "C" volatile gint32 mono_threads_suspend_context_retries;
extern "C" volatile gint32 mono_threads_suspend_context_failures;
extern "C" volatile gint32 sgen_stw_unscanned_sp_out_of_bounds;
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

TEST_F (ThreadStartGC, StartsUnderForcedCollectionsInTheStartWindow)
{
#ifndef MONO_STRESS_THREAD_START
	GTEST_SKIP () << "configure with -DMONO_STRESS_THREAD_START=ON";
#else
	const int count = 10000;
	/* Warm up first, as HandlesComeBackToBaseline does: the first starts
	 * create lazily initialised runtime state that holds strong handles of its
	 * own (8 of them), which is not a leak. */
	ASSERT_EQ (64, start_threads (64, 8));
	size_t baseline = settled_strong_handle_count (0);
	gint32 collections_before = mono_stress_thread_start_collections;

	mono_stress_thread_start = 1;
	int started = start_threads (count, 8);
	mono_stress_thread_start = 0;

	EXPECT_EQ (count, started);
	/* Each worker thread and each starter thread went through the window. */
	EXPECT_GE (mono_stress_thread_start_collections - collections_before, count);

	size_t after = settled_strong_handle_count (baseline);
	EXPECT_LE (after, baseline) << "thread starts leaked " << (after - baseline) << " strong GC handles";
#endif
}

/*
 * The same starts with the collections forced from the creating threads too
 * (mode 2), so eight attached threads keep stopping the world while the
 * others create threads. On Windows that is what exposed GetThreadContext
 * failing on a freshly suspended thread: the stop-the-world then skipped the
 * thread, which ran on unscanned and later joined a Thread object the
 * collection had freed.
 */
TEST_F (ThreadStartGC, StartsWhileOtherThreadsStopTheWorld)
{
#ifndef MONO_STRESS_THREAD_START
	GTEST_SKIP () << "configure with -DMONO_STRESS_THREAD_START=ON";
#else
	const int count = 10000;
#ifdef HOST_WIN32
	gint32 retries_before = mono_threads_suspend_context_retries;
	gint32 failures_before = mono_threads_suspend_context_failures;
	gint32 oob_before = sgen_stw_unscanned_sp_out_of_bounds;
#endif

	mono_stress_thread_start = 3;
	int started = start_threads (count, 8);
	mono_stress_thread_start = 0;

	EXPECT_EQ (count, started);
#ifdef HOST_WIN32
	/* Every unreadable context was recovered by a retry. */
	EXPECT_EQ (0, mono_threads_suspend_context_failures - failures_before);
	RecordProperty ("GetThreadContextRetries", (int) (mono_threads_suspend_context_retries - retries_before));
	RecordProperty ("UnscannedSpOutOfBounds", (int) (sgen_stw_unscanned_sp_out_of_bounds - oob_before));
	printf ("[stress] GetThreadContext retries %d, failures %d, stacks unscanned for SP out of bounds %d\n",
		(int) (mono_threads_suspend_context_retries - retries_before),
		(int) (mono_threads_suspend_context_failures - failures_before),
		(int) (sgen_stw_unscanned_sp_out_of_bounds - oob_before));
#endif
#endif
}

} // namespace
