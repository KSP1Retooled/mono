// Several threads store new objects into an array in the old generation, while
// the main thread runs minor collections back to back. The collector can stop a
// thread after it stores a reference and before it marks the card. Unless the
// thread still holds the object, the collection frees it, and the next
// collection that scans the card crashes.
//
// A store is at risk only if no other store has marked its card since the last
// collection. So each store goes to a different card, and the array has more
// cards than the threads can mark between two collections. Each slot is set
// back to null a fixed number of stores later, so that few objects stay alive.

using System;
using System.Threading;

sealed class Node
{
	public long Tag;

	public Node (long tag)
	{
		Tag = tag;
	}
}

static class Program
{
	const long Magic = 0x5eed0000;
	const int Stride = 65;
	const int Live = 1024;

	static Node[] slots;
	static volatile bool stop;

	static int Fill (int i)
	{
		Node[] s = slots;
		int mask = s.Length - 1;

		for (int k = 0; k < 4096; k++) {
			s [i] = new Node (Magic ^ i);
			s [(i - Stride * Live) & mask] = null;
			i = (i + Stride) & mask;
		}

		return i;
	}

	static void Mutate (object seed)
	{
		int i = (int) seed;

		while (!stop)
			i = Fill (i);
	}

	static int Main (string [] args)
	{
		int seconds = args.Length > 0 ? int.Parse (args [0]) : 20;

		slots = new Node [1 << 22];
		GC.Collect ();

		int count = Math.Max (2, Math.Min (4, Environment.ProcessorCount / 2));
		var threads = new Thread [count];

		for (int t = 0; t < count; t++) {
			threads [t] = new Thread (Mutate);
			threads [t].Start (t * (slots.Length / count));
		}

		long collections = 0;
		DateTime end = DateTime.UtcNow.AddSeconds (seconds);

		while (DateTime.UtcNow < end) {
			GC.Collect (0);
			collections++;
		}

		stop = true;
		foreach (Thread t in threads)
			t.Join ();
		GC.Collect (0);

		int bad = 0;

		for (int i = 0; i < slots.Length; i++) {
			Node n = slots [i];

			if (n != null && n.Tag != (Magic ^ i)) {
				if (bad++ < 10)
					Console.WriteLine ("slot {0}: expected tag {1:x}, read {2:x}", i, Magic ^ i, n.Tag);
			}
		}

		Console.WriteLine ("{0} minor collections, {1} bad slots", collections, bad);
		return bad == 0 ? 0 : 1;
	}
}
