using System;
using System.Collections.Generic;
using System.Text;

using Oxylus.Hosting;
using Oxylus.Interop;

namespace Oxylus;

public static unsafe class RuntimeConsole
{
    static readonly List<Action<string>?> handlers = [];
    static readonly Dictionary<string, int> bindings = [];

    public static bool Register(string name, Action<string> handler, string description = "")
    {
        ArgumentNullException.ThrowIfNull(handler);

        var nameBytes = Encoding.UTF8.GetBytes(name);
        var descriptionBytes = Encoding.UTF8.GetBytes(description);
        var binding = handlers.IndexOf(null);
        if (binding < 0)
        {
            binding = handlers.Count;
            handlers.Add(null);
        }

        OxStatus status;
        fixed (byte* nameData = nameBytes)
        fixed (byte* descriptionData = descriptionBytes)
        {
            status = Runtime.Native.ConsoleRegister(
                new StringView(nameData, nameBytes.Length),
                new StringView(descriptionData, descriptionBytes.Length),
                binding);
        }

        if (status != OxStatus.Ok)
        {
            Log.Warn($"Couldn't register console command '{name}': {status}");
            return false;
        }

        handlers[binding] = handler;
        bindings[name] = binding;
        return true;
    }

    public static void Unregister(string name)
    {
        if (!bindings.Remove(name, out var binding))
        {
            return;
        }

        handlers[binding] = null;

        var nameBytes = Encoding.UTF8.GetBytes(name);
        fixed (byte* data = nameBytes)
        {
            Runtime.Native.ConsoleUnregister(new StringView(data, nameBytes.Length));
        }
    }

    internal static void Run(int binding, StringView args)
    {
        if ((uint)binding < (uint)handlers.Count)
        {
            handlers[binding]?.Invoke(Encoding.UTF8.GetString(args.Data, (int)args.Length).Trim());
        }
    }

    internal static void Release()
    {
        handlers.Clear();
        bindings.Clear();
    }
}
