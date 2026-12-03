using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;

// The process: the command line, the environment, child processes,
// ErrorLevel() and QUIT, and the call stack (ProcName() / ProcLine() /
// ProcFile()).
// One part of HbRuntime; HbRuntime.cs says what the whole is.

public static partial class HbRuntime
{
    // ---- The process: arguments, environment, child processes, exit ----
    // Ports of vm/cmdarg.c, rtl/gete.c, rtl/hbrunfun.c, rtl/hbprocfn.c
    // with hbproces.c, vm/hvm.c (ErrorLevel), vm/initexit.c (__Quit),
    // rtl/idle.c and vm/garbage.c, as they behave on Windows.

    // hb_argc(): how many arguments follow the program's name. Harbour
    // counts its own //switches among them, and so does this.
    public static long hb_argc() => CommandLineArgs().Length - 1;

    // A host that is not a command-line program (an Android service) has
    // no command line and no program file of its own: it says here, before
    // the entry routine runs, what the program is to take as its path
    // (hb_argv( 0 ), hb_DirBase()) and its arguments.
    static string s_cHostProgram;
    static string[] s_aHostArgs;

    public static void SetHostCommandLine(string cProgram, params string[] aArgs)
    {
        s_cHostProgram = cProgram;
        s_aHostArgs = new string[aArgs.Length + 1];
        s_aHostArgs[0] = cProgram;
        aArgs.CopyTo(s_aHostArgs, 1);
    }

    // The program's full path, null when the system gives none
    public static string ProgramPath() => s_cHostProgram ?? Environment.ProcessPath;

    // The program and its arguments, as Environment.GetCommandLineArgs()
    public static string[] CommandLineArgs() => s_aHostArgs ?? Environment.GetCommandLineArgs();

    // hb_argv( [<n>] ): argument n, "" past the last. Argument 0 is the
    // program, as the full path GetModuleFileName() gives — where .NET's
    // own argument 0 is the entry assembly, a .dll.
    public static string hb_argv(decimal n = 0)
    {
        int i = (int) n;
        if (i == 0)
            return ProgramPath() ?? "";
        string[] aArgs = CommandLineArgs();
        return i > 0 && i < aArgs.Length ? aArgs[i] : "";
    }

    // hb_GetEnv( <cName>, [<cDefault>] ): the variable's value; cDefault,
    // or "", when it is not set or the name is empty.
    public static string hb_GetEnv(string cName, string cDefault = null)
    {
        string cValue = string.IsNullOrEmpty(cName) ? null : Environment.GetEnvironmentVariable(cName);
        return cValue ?? cDefault ?? "";
    }

    // GetEnv( <cName> ): hb_GetEnv() without the default
    public static string GetEnv(string cName) => hb_GetEnv(cName);

    // hb_run( <cCommand> ): what the C runtime's system() does — the
    // command through %COMSPEC% /c, in this console — and its exit code;
    // -1 when it could not be started.
    public static long hb_run(string cCommand)
    {
        if (cCommand == null)
            throw new ArgumentException("Argument error (HB_RUN)");
        var psi = new System.Diagnostics.ProcessStartInfo(Environment.GetEnvironmentVariable("ComSpec") ?? "cmd.exe")
        {
            Arguments = "/c " + cCommand,
            UseShellExecute = false,
        };
        return RunAndWait(psi);
    }

    // hb_processRun( <cCommand> ) (rtl/hbprocfn.c, hb_fsProcessRun()): the
    // command line straight to CreateProcess(), no shell, with this
    // process's standard handles; the exit code, or -1 when it could not be
    // started, with FError() set either way.
    public static long hb_processRun(string cCommand)
    {
        if (cCommand == null)
            throw new ArgumentException("Argument error (HB_PROCESSRUN)");
        SplitCommandLine(cCommand, out string cProgram, out string cArgs);
        var psi = new System.Diagnostics.ProcessStartInfo(cProgram)
        {
            Arguments = cArgs,
            UseShellExecute = false,
        };
        return RunAndWait(psi);
    }

    static long RunAndWait(System.Diagnostics.ProcessStartInfo psi)
    {
        try
        {
            using var p = System.Diagnostics.Process.Start(psi);
            p.WaitForExit();
            FsError(0);
            return p.ExitCode;
        }
        catch (System.ComponentModel.Win32Exception e)
        {
            FsError(WinToDosError(e.NativeErrorCode));
            return -1;
        }
    }

    // How CreateProcess() reads a command line it is given without an
    // application name: the program is the first token — up to the closing
    // quote when it starts with one — and the rest is passed on as it is.
    static void SplitCommandLine(string cCommand, out string cProgram, out string cArgs)
    {
        string c = cCommand.TrimStart();
        int nEnd;
        if (c.StartsWith('"'))
        {
            nEnd = c.IndexOf('"', 1);
            cProgram = nEnd < 0 ? c.Substring(1) : c.Substring(1, nEnd - 1);
            nEnd = nEnd < 0 ? c.Length : nEnd + 1;
        }
        else
        {
            nEnd = c.IndexOfAny(new[] { ' ', '\t' });
            if (nEnd < 0)
                nEnd = c.Length;
            cProgram = c.Substring(0, nEnd);
        }
        cArgs = c.Substring(nEnd).TrimStart();
    }

    // ErrorLevel( [<nNew>] ): the exit code the program will end with,
    // which a new value replaces. One for the whole process, as in Harbour;
    // Main returns it (easipos-transpiled host/).
    static int s_errorLevel;

    public static long ErrorLevel() => s_errorLevel;

    public static long ErrorLevel(decimal nNew)
    {
        int nPrev = s_errorLevel;
        s_errorLevel = (int) nNew;
        return nPrev;
    }

    // __Quit() — QUIT: ends the calling thread, and the program when that is
    // the main thread, with ErrorLevel() as its exit code (hb_vmRequestQuit).
    // Under RunEntry it unwinds the thread as Harbour does — ALWAYS blocks
    // run, no BEGIN SEQUENCE takes it; outside one it ends the process at
    // once. Harbour runs its EXIT procedures on the way out; the corpus has
    // none.
    public static void __Quit()
    {
        if (t_inEntry)
            throw new HbQuit();
        Environment.Exit(s_errorLevel);
    }

    // hb_idleSleep( <nSeconds> ): sleep. Harbour runs its idle tasks (the
    // GC) while it waits; .NET does that on threads of its own. It sleeps in
    // slices, so a quit request (hb_threadQuitRequest) ends the thread here.
    public static object? hb_idleSleep(decimal nSeconds = 0)
    {
        QuitCheck();
        long nEnd = Environment.TickCount64 +
                    (nSeconds <= 0 ? 0 : (long) Math.Min(nSeconds * 1000m, int.MaxValue));
        do
        {
            long nLeft = nEnd - Environment.TickCount64;
            System.Threading.Thread.Sleep((int) Math.Clamp(nLeft, 0, QuitSliceMs));
            QuitCheck();
        }
        while (Environment.TickCount64 < nEnd);
        return null;
    }

    // hb_gcAll( [<lForce>] ): a full collection, the destructors of what it
    // freed run before it returns, as Harbour's do: ORM tests close a
    // connection or release an exclusive table by dropping the last
    // reference and collecting. A caller must not hold a lock a destructor
    // takes (ormsql.prg's AddOpenORMTable() lets go of its own first).
    // An object waiting for its destructor keeps what it references alive
    // through that collection, so what only it held (a table's connection,
    // a SafeHandle that closes the file) is freed by the second one, and its
    // finalizer waited for too: Harbour's reference counts free the chain at
    // once (ormtestsuite.prg deletes the database file straight after).
    public static object? hb_gcAll(bool lForce = true)
    {
        GC.Collect();
        GC.WaitForPendingFinalizers();
        GC.Collect();
        GC.WaitForPendingFinalizers();
        return null;
    }

    // Version(): what the program runs on. Once the port is the product the
    // Harbour code is gone (Alex, 2026-09-21), so this is .NET's own
    // description, ".NET 10.0.x".
    public static string Version() => System.Runtime.InteropServices.RuntimeInformation.FrameworkDescription;

    // ---- The call stack ----
    // ProcName( [<n>] ), ProcLine( [<n>] ), ProcFile( [<n>] ) (vm/proc.c):
    // the routine n calls up the stack — 0 is the one calling ProcName() —
    // its source file and its line in it. Once the port is the product the
    // C# is the source (Alex, 2026-09-21), so they name the C# method, its
    // .cs file and its line. File and line come from the debug symbols —
    // "" and 0 without them — and an optimised build may inline a small
    // routine out of the stack altogether. The runtime's own frames
    // (reflection, the call sites behind `dynamic`) are not routines, and
    // are not counted.

    [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
    public static string ProcName(decimal nLevel = 0) => RoutineName(CallerFrame(nLevel));

    [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
    public static long ProcLine(decimal nLevel = 0) => CallerFrame(nLevel)?.GetFileLineNumber() ?? 0;

    [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
    public static string ProcFile(decimal nLevel = 0) => Path.GetFileName(CallerFrame(nLevel)?.GetFileName() ?? "");

    // One level of ProcStack(): what ProcName(), ProcLine() and ProcFile()
    // give for it.
    public readonly record struct ProcFrame(string Name, long Line, string File);

    // ProcStack( [<n>] ): every routine from level n up, as ProcName(),
    // ProcLine() and ProcFile() would give them, from one walk of the stack
    // where those take one each per call. Not Harbour's: for code that
    // wants every level, Stack2Str() in a #pragma BEGINCSHARP block.
    [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
    public static List<ProcFrame> ProcStack(decimal nLevel = 0) =>
        nLevel < 0 ? [] :
        new System.Diagnostics.StackTrace(1, true).GetFrames()
            .Where(IsRoutine)
            .Skip((int) nLevel)
            .Select(f => new ProcFrame(RoutineName(f), f.GetFileLineNumber(), Path.GetFileName(f.GetFileName() ?? "")))
            .ToList();

    // The routine nLevel above the caller of ProcName() / ProcLine() /
    // ProcFile(): the trace starts past this method and the ProcXxx() that
    // called it.
    [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
    static System.Diagnostics.StackFrame CallerFrame(decimal nLevel)
    {
        int n = (int) nLevel;
        if (n < 0)
            return null;
        foreach (var f in new System.Diagnostics.StackTrace(2, true).GetFrames())
            if (IsRoutine(f) && n-- == 0)
                return f;
        return null;
    }

    // Whether a frame is one of the program's routines. The runtime's own
    // frames are not, and neither is HbRuntime's machinery hidden from the
    // stack trace (the error launcher, a block's invocation).
    static bool IsRoutine(System.Diagnostics.StackFrame f)
    {
        var m = f.GetMethod();
        string ns = m?.DeclaringType?.Namespace ?? "";
        if (m?.DeclaringType == null || ns == "System" || ns.StartsWith("System.") || ns.StartsWith("Microsoft."))
            return false;
        return !m.IsDefined(typeof(System.Diagnostics.StackTraceHiddenAttribute), false);
    }

    // A routine as C# names it: one of Program's functions by its own name,
    // a method with its class ("Transaction.SetAllValues"), and a codeblock —
    // compiled to "<Outer>b__3_0" in a closure class nested in the routine's
    // own — as Harbour writes one, "(b)" and the routine it sits in.
    static string RoutineName(System.Diagnostics.StackFrame f)
    {
        var m = f?.GetMethod();
        if (m == null)
            return "";
        string cName = m.Name;
        Type t = m.DeclaringType;
        int nEnd = cName.IndexOf('>');
        bool lBlock = cName.StartsWith('<') && nEnd > 1;
        if (lBlock)
        {
            cName = cName.Substring(1, nEnd - 1);
            while (t?.DeclaringType != null && t.Name.StartsWith('<'))
                t = t.DeclaringType;
        }
        string cRoutine = t == null || t.Name == "Program" ? cName : t.Name + "." + cName;
        return lBlock ? "(b)" + cRoutine : cRoutine;
    }
}
