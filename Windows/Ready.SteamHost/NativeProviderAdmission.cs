// SPDX-License-Identifier: GPL-3.0-only
using Microsoft.Win32.SafeHandles;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;

namespace Ready.SteamHost;

// One process/admission, never a persistent metadata cache. Windows read-share
// handles deny write/delete while retained. They do not sandbox Unix same-UID
// writers under Wine; stable identity/metadata is checked before/after loading.
internal sealed class NativeProviderAdmission : IDisposable
{
    private readonly List<HeldDirectory> directories = [];
    private readonly Dictionary<string, HeldFile> files = new(StringComparer.OrdinalIgnoreCase);
    private bool disposed;
    private JsonElement image;
    internal string ClientPath { get; private set; } = "";
    internal int FilesHashed { get; private set; }

    [StructLayout(LayoutKind.Sequential)]
    private struct FileInfo
    {
        internal uint Attributes;
        internal System.Runtime.InteropServices.ComTypes.FILETIME Creation, Access, Write;
        internal uint Volume, SizeHigh, SizeLow, Links, IndexHigh, IndexLow;
        internal readonly bool SameObject(FileInfo b) => Attributes == b.Attributes && Volume == b.Volume
            && IndexHigh == b.IndexHigh && IndexLow == b.IndexLow
            && Creation.dwHighDateTime == b.Creation.dwHighDateTime && Creation.dwLowDateTime == b.Creation.dwLowDateTime;
        internal readonly bool Same(FileInfo b) => SameObject(b) && SizeHigh == b.SizeHigh && SizeLow == b.SizeLow
            && Write.dwHighDateTime == b.Write.dwHighDateTime && Write.dwLowDateTime == b.Write.dwLowDateTime;
    }
    [StructLayout(LayoutKind.Sequential)]
    private struct BasicInfo
    {
        internal long Creation, Access, Write, Change;
        internal uint Attributes;
    }
    private readonly record struct Snapshot(FileInfo Info, long Change, string Path)
    {
        internal bool SameObject(Snapshot other) => Info.SameObject(other.Info) && Path.Equals(other.Path, StringComparison.OrdinalIgnoreCase);
        internal bool Same(Snapshot other) => SameObject(other) && Info.Same(other.Info) && Change == other.Change;
    }
    private sealed record HeldFile(string Path, FileStream Stream, Snapshot Identity, string Hash);
    private sealed record HeldDirectory(string Path, SafeFileHandle Handle, Snapshot Identity);
    private NativeProviderAdmission() { }

    internal static NativeProviderAdmission Open(string root, IReadOnlyList<JsonDocument> maps, int bits)
    {
        if (bits is not (32 or 64)) throw new InvalidDataException("native_provider_architecture");
        var proof = new NativeProviderAdmission();
        try
        {
            root = Path.GetFullPath(root);
            // Swift admits the canonical provider root. Retain that directory;
            // opening drive/mount ancestors would exceed the worker's read scope.
            proof.directories.Add(OpenDirectory(root));
            string[] names = bits == 64 ? ["steamclient64.dll", "tier0_s64.dll", "vstdlib_s64.dll"]
                : ["steamclient.dll", "tier0_s.dll", "vstdlib_s.dll"];
            foreach (string name in names)
            {
                string path = Path.Combine(root, name);
                var handle = OpenHandle(path, false);
                FileStream? stream = null;
                try
                {
                    var before = Inspect(handle, false);
                    if (!before.Path.Equals(path, StringComparison.OrdinalIgnoreCase)) throw new InvalidDataException("native_provider_path_mismatch");
                    stream = new FileStream(handle, FileAccess.Read, 65536, false);
                    string hash = Convert.ToHexStringLower(SHA256.HashData(stream));
                    proof.FilesHashed++;
                    if (!before.Same(Inspect(handle, false))) throw new InvalidDataException("native_provider_changed");
                    proof.files.Add(name, new HeldFile(path, stream, before, hash));
                    stream = null;
                }
                catch { if (stream is not null) stream.Dispose(); else handle.Dispose(); throw; }
            }
            var matching = maps.Where(map => proof.files.All(pair =>
                map.RootElement.GetProperty("files").TryGetProperty(pair.Key, out var expected) && expected.GetString() == pair.Value.Hash)).ToArray();
            if (matching.Length != 1) throw new InvalidDataException("native_provider_not_pinned");
            proof.ClientPath = proof.files[names[0]].Path;
            proof.image = matching[0].RootElement.GetProperty("images").EnumerateArray().Single(i =>
                i.GetProperty("bits").GetInt32() == bits && i.GetProperty("sha256").GetString() == proof.files[names[0]].Hash);
            proof.ValidateStableFiles();
            return proof;
        }
        catch { proof.Dispose(); throw; }
    }

    private static HeldDirectory OpenDirectory(string path)
    {
        var handle = OpenHandle(path, true);
        try
        {
            var info = Inspect(handle, true);
            if (!info.Path.Equals(path, StringComparison.OrdinalIgnoreCase)) throw new InvalidDataException("native_provider_path_mismatch");
            return new HeldDirectory(path, handle, info);
        }
        catch { handle.Dispose(); throw; }
    }
    private static SafeFileHandle OpenHandle(string path, bool directory)
    {
        // OPEN_REPARSE_POINT rejects the link itself instead of validating its target.
        // The provider directory denies DELETE/rename, permitting sibling writes.
        var handle = CreateFileW(path, directory ? 0x80u : 0x80000000u, directory ? 3u : 1u, 0, 3,
            0x00200000u | (directory ? 0x02000000u : 0x08000000u), 0);
        if (handle.IsInvalid) { handle.Dispose(); throw new InvalidDataException("native_provider_open_failed"); }
        return handle;
    }
    private static Snapshot Inspect(SafeFileHandle handle, bool directory)
    {
        if (!GetFileInformationByHandle(handle, out var value) || (value.Attributes & 0x400) != 0
            || ((value.Attributes & 0x10) != 0) != directory)
            throw new InvalidDataException("native_provider_unsafe_file");
        // ChangeTime catches ordinary in-place replacements which preserve mtime.
        // Unsupported/error fails admission; no weaker timestamp-only fallback.
        if (!GetFileInformationByHandleEx(handle, 0, out var basic, (uint)Marshal.SizeOf<BasicInfo>())
            || basic.Attributes != value.Attributes) throw new InvalidDataException("native_provider_change_time_unavailable");
        var path = new StringBuilder(32768);
        uint length = GetFinalPathNameByHandleW(handle, path, (uint)path.Capacity, 0);
        if (length == 0 || length >= path.Capacity) throw new InvalidDataException("native_provider_final_path_unavailable");
        string finalPath = path.ToString();
        if (finalPath.StartsWith(@"\\?\UNC\", StringComparison.OrdinalIgnoreCase)) finalPath = @"\\" + finalPath[8..];
        else if (finalPath.StartsWith(@"\\?\", StringComparison.Ordinal)) finalPath = finalPath[4..];
        return new Snapshot(value, basic.Change, System.IO.Path.GetFullPath(finalPath));
    }
    internal void ValidateStableFiles()
    {
        ObjectDisposedException.ThrowIf(disposed, this);
        foreach (var directory in directories)
        {
            using var current = OpenHandle(directory.Path, true);
            if (!directory.Identity.SameObject(Inspect(directory.Handle, true)) || !directory.Identity.SameObject(Inspect(current, true)))
                throw new InvalidDataException("native_provider_directory_changed");
        }
        foreach (var file in files.Values)
        {
            using var current = OpenHandle(file.Path, false);
            if (!file.Identity.Same(Inspect(file.Stream.SafeFileHandle, false)) || !file.Identity.Same(Inspect(current, false)))
                throw new InvalidDataException("native_provider_changed");
        }
    }
    internal bool MatchesLoadedModules(nint client)
    {
        ValidateStableFiles();
        foreach (var pair in files)
        {
            nint module = GetModuleHandleW(pair.Key);
            var path = new StringBuilder(32768);
            uint length = module == 0 ? 0 : GetModuleFileNameW(module, path, (uint)path.Capacity);
            if (module == 0 || pair.Value.Path == ClientPath && module != client || length == 0 || length >= path.Capacity
                || !Path.GetFullPath(path.ToString()).Equals(pair.Value.Path, StringComparison.OrdinalIgnoreCase)) return false;
        }
        ValidateStableFiles();
        return true;
    }
    internal JsonElement ImageForLoadedModule(nint client)
    {
        if (!MatchesLoadedModules(client)) throw new InvalidDataException("native_provider_module_mismatch");
        return image;
    }
    public void Dispose()
    {
        if (disposed) return;
        disposed = true;
        foreach (var file in files.Values) file.Stream.Dispose();
        foreach (var directory in directories) directory.Handle.Dispose();
    }
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] private static extern SafeFileHandle CreateFileW(string path, uint access, uint share, nint security, uint disposition, uint flags, nint template);
    [DllImport("kernel32.dll", SetLastError = true)] [return: MarshalAs(UnmanagedType.Bool)] private static extern bool GetFileInformationByHandle(SafeFileHandle handle, out FileInfo info);
    [DllImport("kernel32.dll", SetLastError = true)] [return: MarshalAs(UnmanagedType.Bool)] private static extern bool GetFileInformationByHandleEx(SafeFileHandle handle, int kind, out BasicInfo info, uint size);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] private static extern uint GetFinalPathNameByHandleW(SafeFileHandle handle, StringBuilder path, uint count, uint flags);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] private static extern nint GetModuleHandleW(string name);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] private static extern uint GetModuleFileNameW(nint module, StringBuilder path, uint count);
}
