// SPDX-License-Identifier: MIT
// NotePad-LiteIDE C# 语法演示（六次审查 RAC-33/34）：现代关键字、逐字/原始/插值字符串、
// 预处理指令、record/async/var/where/nameof 等。
#region Usings
using System;
using System.Collections.Generic;
using System.Threading.Tasks;
#endregion

namespace NoteIDE.Demo;

/// <summary>不可变数据载体（C# 9 record）。</summary>
public sealed record Person(string Name, int Age)
{
    public required string Id { get; init; }
    public string Display => $"{Name} ({Age})";
}

public static class Samples
{
    private const string VerbatimPath = @"C:\Users\demo\Documents\";
    private const string RawText = """{"kind": "raw", "ok": true}""";
    private static readonly dynamic Any = 42;

    public static async Task<int> CountAsync(IEnumerable<int> values, int limit = 10)
    {
        var total = 0;
        await Task.Yield();
        foreach (var value in values)
        {
            if (value is not > 0) continue;
            total += value;
        }
        return Math.Min(total, limit);
    }

    public static string Classify(int code) => code switch
    {
        200 => "ok",
        404 => "not found",
        _ when code >= 500 => "server error",
        _ => "unknown",
    };

    public static void Main()
    {
        var person = new Person("Ada", 36) { Id = nameof(Main) };
        Console.WriteLine($"Hello {person.Display} @ {VerbatimPath}");
        Console.WriteLine(RawText + " " + Any);
        int code = 200;
        switch (code)
        {
            case 200:
                Console.WriteLine("case with string: ok");
                break;
            default:
                break;
        }
        int? maybe = null;
        string label = maybe.HasValue ? $"v={maybe.Value}" : "none";
        Console.WriteLine(label);
    }
}
