using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Text.RegularExpressions;
using System.Threading;
using NotifyServer.Client;

internal static class Program
{
	private const string M = "NotificationHistoryTile";
	private static string serverPath;
	private static Process server;
	private static readonly List<string> serverLog = new List<string> ();
	private static readonly NotifyServerPipeClient client = new NotifyServerPipeClient ();
	private static int passed;

	private static int Main (string [] args)
	{
		serverPath = args.Length > 0 ? args [0] : Path.Combine (AppDomain.CurrentDomain.BaseDirectory, "NotifyServer.exe");
		if (args.Length > 1 && !string.IsNullOrEmpty (args [1]))
		{
			string logDirectory = Path.GetDirectoryName (args [1]);
			if (!string.IsNullOrEmpty (logDirectory)) Directory.CreateDirectory (logDirectory);
			Console.SetOut (new StreamWriter (args [1], false, new System.Text.UTF8Encoding (true)) { AutoFlush = true });
		}
		try
		{
			RunAll ();
			Console.WriteLine ("ALL PASS " + passed);
			return 0;
		}
		catch (Exception ex)
		{
			Console.WriteLine ("FAILED after " + passed + " checks: " + ex);
			DumpServerLog ();
			return 1;
		}
		finally
		{
			KillServer ();
		}
	}

	private static void DumpServerLog ()
	{
		try
		{
			lock (serverLog) { foreach (var l in serverLog) Console.WriteLine ("[server] " + l); }
		}
		catch { }
	}

	private static void Check (bool condition, string name)
	{
		if (!condition) throw new Exception ("check failed: " + name);
		passed++;
	}

	private static void StartServer (params string [] arguments)
	{
		if (!File.Exists (serverPath)) throw new Exception ("NotifyServer.exe not found: " + serverPath);
		foreach (var p in Process.GetProcessesByName ("NotifyServer"))
		{
			try { if (p.Id != Process.GetCurrentProcess ().Id) throw new Exception ("Another NotifyServer.exe is already running (PID " + p.Id + "). Stop it before running these tests."); }
			finally { p.Dispose (); }
		}
		lock (serverLog) serverLog.Clear ();
		var psi = new ProcessStartInfo (serverPath);
		foreach (var a in arguments) psi.Arguments += (psi.Arguments.Length == 0 ? "" : " ") + a;
		psi.WorkingDirectory = Path.GetDirectoryName (serverPath);
		psi.UseShellExecute = false;
		psi.CreateNoWindow = true;
		psi.RedirectStandardOutput = true;
		psi.RedirectStandardError = true;
		psi.RedirectStandardInput = false;
		server = new Process ();
		server.StartInfo = psi;
		server.OutputDataReceived += delegate (object s, DataReceivedEventArgs e) { if (e.Data != null) lock (serverLog) serverLog.Add (e.Data); };
		server.ErrorDataReceived += delegate (object s, DataReceivedEventArgs e) { if (e.Data != null) lock (serverLog) serverLog.Add ("ERR " + e.Data); };
		server.Start ();
		server.BeginOutputReadLine ();
		server.BeginErrorReadLine ();
		WaitUntilListening ();
	}

	private static void WaitUntilListening ()
	{
		Stopwatch sw = Stopwatch.StartNew ();
		while (sw.ElapsedMilliseconds < 7000)
		{
			if (server.HasExited) throw new Exception ("NotifyServer exited during startup, code=" + server.ExitCode);
			try { client.GetState (); return; }
			catch (NotifyServerConnectionException) { Thread.Sleep (40); }
		}
		throw new Exception ("NotifyServer pipe did not become ready.");
	}

	private static void KillServer ()
	{
		Process p = server;
		server = null;
		if (p == null) return;
		try
		{
			if (!p.HasExited)
			{
				try { client.Shutdown (); } catch { }
				if (!p.WaitForExit (2000))
				{
					try { p.Kill (); p.WaitForExit (2000); } catch { }
				}
			}
		}
		catch { }
		finally { p.Dispose (); }
	}

	private static long RefCount (string shown)
	{
		var m = Regex.Match (shown, @"Hook ref count:\s*(-?\d+)");
		if (!m.Success) throw new Exception ("ref count missing in show output: " + shown);
		return long.Parse (m.Groups [1].Value, CultureInfo.InvariantCulture);
	}

	private static int LeaseCount (string shown)
	{
		var m = Regex.Match (shown, @"Timed counted leases:\s*(\d+)");
		if (!m.Success) throw new Exception ("lease count missing in show output: " + shown);
		return int.Parse (m.Groups [1].Value, CultureInfo.InvariantCulture);
	}

	private static void ResetClean ()
	{
		client.SendCommand ("unregister");
		string st = client.GetState ();
		Check (RefCount (st) == 0, "cleanup ref count zero");
		Check (!st.Contains ("Timed plain registration: ACTIVE"), "cleanup plain inactive");
		Check (LeaseCount (st) == 0, "cleanup counted leases zero");
	}

	private static void ExpectAlive (string why)
	{
		Thread.Sleep (40);
		if (server.HasExited) throw new Exception ("server unexpectedly exited: " + why);
	}

	private static void ExpectExit (int timeoutMs, string why)
	{
		if (!server.WaitForExit (timeoutMs)) throw new Exception ("server did not exit in time: " + why);
		Check (server.HasExited, why);
	}

	private static string RunSecondary (params string [] arguments)
	{
		var psi = new ProcessStartInfo (serverPath);
		foreach (var a in arguments) psi.Arguments += (psi.Arguments.Length == 0 ? "" : " ") + a;
		psi.WorkingDirectory = Path.GetDirectoryName (serverPath);
		psi.UseShellExecute = false;
		psi.CreateNoWindow = true;
		psi.RedirectStandardOutput = true;
		psi.RedirectStandardError = true;
		using (var p = Process.Start (psi))
		{
			string output = p.StandardOutput.ReadToEnd () + p.StandardError.ReadToEnd ();
			if (!p.WaitForExit (6000)) { try { p.Kill (); } catch { } throw new Exception ("secondary invocation hung"); }
			return output;
		}
	}

	private sealed class Saved
	{
		public long RefCount;
		public bool HasHookLease;
		public bool HasMoreLeases;
	}

	private static Saved SaveState ()
	{
		string st = client.GetState ();
		return new Saved { RefCount = RefCount (st), HasHookLease = false, HasMoreLeases = LeaseCount (st) > 0 };
	}

	private static void RunAll ()
	{
		Console.WriteLine ("Testing NotifyServer timed registration and C# pipe client");
		Console.WriteLine ("Server: " + serverPath);

		// 1. Plain default timeout is 30000 ms; repeated plain request resets the one countdown; expiry unregisters but stays alive.
		StartServer ();
		ResetClean ();
		Console.WriteLine ("[1] plain default/renew/default expiry");
		var r = client.RegisterWithTimeout ();
		Check (r.Success && r.Mode == "plain" && r.Action == "start" && r.TimeoutMilliseconds == 30000 && r.ReferenceCount == 1 && r.ExitMode == "none", "default 30000ms plain start");
		Check (RefCount (client.GetState ()) == 1, "plain registration has ref 1");
		Thread.Sleep (900);
		r = client.RegisterWithTimeout (1200, TimedRegistrationOptions.None);
		Check (r.Success && r.Action == "renew" && r.TimeoutMilliseconds == 1200 && r.ReferenceCount == 1, "plain renewal");
		Thread.Sleep (800);
		ExpectAlive ("plain renewed lease should still be alive");
		Check (client.GetState ().Contains ("Timed plain registration: ACTIVE"), "renew reset the countdown");
		Thread.Sleep (650);
		ExpectAlive ("plain default expiry must not exit server");
		string st = client.GetState ();
		Check (RefCount (st) == 0 && !st.Contains ("Timed plain registration: ACTIVE"), "plain expiry unregisters and clears timer");
		Console.WriteLine ("PASS plain default/renew/default expiry");

		// 2. Default plain CLI form (-register-timeout with optional timeout) through secondary -> primary pipe.
		Console.WriteLine ("[2] CLI secondary forwarding");
		string cli = RunSecondary ("-register-timeout");
		Check (cli.Contains ("TIMED_OK mode=plain action=start timeout_ms=30000"), "CLI bare -register-timeout means 30000ms");
		ExpectAlive ("secondary exits, primary holds plain lease");
		Check (RefCount (client.GetState ()) == 1, "CLI forwarded plain registration");
		cli = RunSecondary ("-register-timeout", "5000");
		Check (cli.Contains ("TIMED_OK mode=plain action=renew timeout_ms=5000"), "CLI numbered renewal");
		cli = RunSecondary ("-register-timeout", "700", "-add-ref", "-un-ref-exit");
		Check (cli.Contains ("TIMED_OK mode=counted action=add-ref timeout_ms=700"), "CLI counted modifiers forwarded");
		Check (cli.Contains ("exit_mode=un-ref-exit"), "CLI un-ref-exit forwarded");
		Check (RefCount (client.GetState ()) == 2 && LeaseCount (client.GetState ()) == 1, "plain + counted refs present");
		// Counted lease expires after ~700ms, but plain remains -> ref goes 2 -> 1 and -un-ref-exit must keep server.
		Thread.Sleep (950);
		ExpectAlive ("un-ref-exit counted lease expired while plain holds a ref");
		st = client.GetState ();
		Check (RefCount (st) == 1 && LeaseCount (st) == 0 && st.Contains ("Timed plain registration: ACTIVE"), "counted decrement left plain ref alive");
		r = client.Renew (300);
		Check (r.Success && r.Action == "renew" && r.TimeoutMilliseconds == 300, "plain renewal shortens current countdown");
		Thread.Sleep (520);
		ExpectAlive ("plain default still does not exit");
		Check (RefCount (client.GetState ()) == 0, "plain eventually unregisters");
		Console.WriteLine ("PASS CLI forwarding + un-ref-exit stays when refs remain");

		// 3. Counted leases are independent. -un-ref-exit exits only when decrement reaches zero/unregisters.
		Console.WriteLine ("[3] counted leases independent + un-ref-exit at zero");
		ResetClean ();
		r = client.RegisterWithTimeout (800, TimedRegistrationOptions.AddReference | TimedRegistrationOptions.ExitOnUnreferencedTimeout);
		Check (r.Success && r.IsCounted && r.Action == "add-ref" && r.ReferenceCount == 1 && r.ActiveTimedReferences == 1 && r.ExitMode == "un-ref-exit" && r.LeaseId.HasValue, "first counted lease");
		long id1 = r.LeaseId.Value;
		Thread.Sleep (500);
		r = client.RegisterWithTimeout (800, TimedRegistrationOptions.AddReference | TimedRegistrationOptions.ExitOnUnreferencedTimeout);
		Check (r.Success && r.ReferenceCount == 2 && r.ActiveTimedReferences == 2 && r.LeaseId.HasValue && r.LeaseId.Value != id1, "second counted lease adds ref");
		Thread.Sleep (480); // first age ~980ms, second age ~480ms
		ExpectAlive ("first counted expiry leaves second ref");
		st = client.GetState ();
		Check (RefCount (st) == 1 && LeaseCount (st) == 1, "first lease decremented only its own ref");
		ExpectExit (2500, "un-ref-exit should exit when final counted lease reaches zero");
		Console.WriteLine ("PASS counted independent expiry + un-ref-exit at zero");

		// 4. -un-exit has priority even when another ref remains and both flags are supplied.
		Console.WriteLine ("[4] -un-exit priority over -un-ref-exit");
		StartServer ();
		ResetClean ();
		r = client.RegisterWithTimeout (5000, TimedRegistrationOptions.None);
		Check (r.Success && r.ReferenceCount == 1, "plain long ref");
		r = client.RegisterWithTimeout (450, TimedRegistrationOptions.AddReference | TimedRegistrationOptions.ExitOnTimeout | TimedRegistrationOptions.ExitOnUnreferencedTimeout);
		Check (r.Success && r.IsCounted && r.ExitMode == "un-exit" && r.ReferenceCount == 2, "both exit flags reported as un-exit");
		ExpectExit (2500, "-un-exit must exit regardless of remaining plain reference");
		Console.WriteLine ("PASS -un-exit priority");

		// 5. Counted default expiry: decrement to zero unregisters, does not exit without exit flag.
		Console.WriteLine ("[5] counted default expiry unregisters but stays alive");
		StartServer ();
		ResetClean ();
		r = client.RegisterWithTimeout (450, TimedRegistrationOptions.AddReference);
		Check (r.Success && r.ReferenceCount == 1 && r.ExitMode == "none", "counted default start");
		Thread.Sleep (750);
		ExpectAlive ("counted default expiry must not exit");
		st = client.GetState ();
		Check (RefCount (st) == 0 && LeaseCount (st) == 0, "counted default expired down to zero");
		Console.WriteLine ("PASS counted default expiry");

		// 6. -un-exit plain also exits; invalid requests are rejected without changing active state.
		Console.WriteLine ("[6] validation + plain -un-exit");
		var bad = client.RegisterWithTimeout (30000, TimedRegistrationOptions.ExitOnTimeout);
		// Above is valid default 30000 with plain un-exit, cancel it before expiry with force unregister.
		Check (bad.Success && bad.ExitMode == "un-exit" && bad.TimeoutMilliseconds == 30000, "plain un-exit accepted");
		client.SendCommand ("unregister");
		foreach (var invalid in new [] { "register-timeout 0", "register-timeout -5", "register-timeout 2147483648", "register-timeout abc", "register-timeout 500 nope" })
		{
			string raw = client.SendCommand (invalid);
			Check (raw.StartsWith ("TIMED_ERR ", StringComparison.Ordinal), "invalid rejected: " + invalid);
		}
		st = client.GetState ();
		Check (RefCount (st) == 0 && LeaseCount (st) == 0 && !st.Contains ("Timed plain registration: ACTIVE"), "invalid commands left state clean");
		r = client.RegisterWithTimeout (350, TimedRegistrationOptions.ExitOnTimeout);
		Check (r.Success && r.Action == "start", "plain un-exit start");
		ExpectExit (2500, "plain -un-exit exits on expiry");
		Console.WriteLine ("PASS validation + plain -un-exit");

		// 7. Stop/restart with initial CLI args: primary executes timed command itself.
		Console.WriteLine ("[7] primary CLI initial timed registration");
		KillServer ();
		StartServer ("-register-timeout", "900", "-add-ref", "-un-exit");
		WaitUntilListening ();
		st = client.GetState ();
		Check (RefCount (st) == 1 && LeaseCount (st) == 1 && st.Contains ("Timed counted leases: 1"), "primary CLI registered counted lease");
		Check (st.Contains ("timeout_ms=900") && st.Contains ("exit_mode=un-exit"), "primary CLI parsed timeout and exit flag");
		r = client.Renew (1200);
		Check (r.Success && r.Action == "start" && r.Mode == "plain", "pipe plain registration while counted lease exists");
		// Counted -un-exit must still close even though a longer plain lease now exists.
		ExpectExit (2500, "counted -un-exit expires regardless of later plain ref");
		Console.WriteLine ("PASS primary CLI initial registration + un-exit regardless of plain ref");
	}
}
