/*
 * The managed half of test-thread-start-gc.cpp.
 *
 * Starts threads the way applications do -- a closure delegate plus a start
 * argument -- while the heap keeps moving. Each thread checks that the
 * delegate it runs and the argument it receives are the ones its creator
 * passed. A start that reads a stale reference out of the runtime's StartInfo
 * either faults outright or sees the wrong (moved or reused) object, which
 * Mismatches counts.
 */
using System;
using System.Threading;

public sealed class Payload
{
	public int Value;
	public object[] Ballast;
}

public static class ThreadStartGcHost
{
	static int completed;
	static int mismatches;

	/* Old objects that keep pointing at young ones, so stores go old -> young. */
	static object[] aged = new object[1024];

	static void Churn (int seed)
	{
		for (int i = 0; i < 64; i++) {
			var junk = new object[8];
			junk[0] = new byte[(seed + i) % 512 + 16];
			aged[(seed * 31 + i) & (aged.Length - 1)] = junk;
		}
	}

	static void StartOne (int value)
	{
		var payload = new Payload { Value = value, Ballast = new object[4] };
		int expected = value;
		Churn (value);
		var thread = new Thread (o => {
			var p = o as Payload;
			if (p == null || p.Value != expected)
				Interlocked.Increment (ref mismatches);
			Interlocked.Increment (ref completed);
		});
		thread.Start (payload);
		thread.Join ();
	}

	/*
	 * Starts `count` threads from `loops` concurrent starter threads. Returns
	 * the number of threads that ran their delegate with the right argument,
	 * or the negated number of mismatches if any.
	 */
	public static int Run (int count, int loops)
	{
		completed = 0;
		mismatches = 0;
		int perLoop = count / loops;
		var starters = new Thread[loops];
		for (int l = 0; l < loops; l++) {
			int baseValue = l * perLoop;
			starters[l] = new Thread (() => {
				for (int i = 0; i < perLoop; i++)
					StartOne (baseValue + i);
			});
			starters[l].Start ();
		}
		foreach (var s in starters)
			s.Join ();
		if (mismatches != 0)
			return -mismatches;
		return completed;
	}

	public static int Main ()
	{
		int n = Run (1000, 4);
		Console.WriteLine ("completed: " + n);
		return n == 1000 ? 0 : 1;
	}
}
