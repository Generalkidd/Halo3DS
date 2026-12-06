// Only managed APIs built into Windows 7 SP1 and .NET Framework 4.7.2 are used here.
using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Text;
using System.Web.Script.Serialization;

namespace HaloSetup
{
    public static class LegacyEnvironment
    {
        static readonly System.Diagnostics.Stopwatch clock = System.Diagnostics.Stopwatch.StartNew();
        public static long TickCount64 { get { return clock.ElapsedMilliseconds; } }
    }
    public static class LegacyConvert
    {
        public static string ToHexStringLower(byte[] value) { return BitConverter.ToString(value).Replace("-", "").ToLowerInvariant(); }
    }
    public sealed class JsonSerializerOptions { public bool WriteIndented { get; set; } }
    public static class JsonSerializer
    {
        static JavaScriptSerializer Create() { return new JavaScriptSerializer { MaxJsonLength = 8 * 1024 * 1024, RecursionLimit = 128 }; }
        public static T Deserialize<T>(Stream stream) { using (var reader = new StreamReader(stream)) return Create().Deserialize<T>(reader.ReadToEnd()); }
        public static byte[] SerializeToUtf8Bytes(object value, JsonSerializerOptions ignored) { return Encoding.UTF8.GetBytes(Create().Serialize(value)); }
    }
    public static class LegacyCompression
    {
        public static Stream OpenZlib(Stream source)
        {
            int cmf = source.ReadByte(), flg = source.ReadByte();
            Data.Require(cmf >= 0 && flg >= 0 && (cmf & 15) == 8 && (cmf >> 4) <= 7 &&
                ((cmf << 8) + flg) % 31 == 0 && (flg & 32) == 0, "The map has an invalid zlib header.");
            // Framework 4.7.2 DeflateStream takes raw DEFLATE. The complete compressed
            // input and expanded output are independently SHA-256 verified by Installer.
            return new DeflateStream(source, CompressionMode.Decompress, true);
        }
    }
    public struct ByteSlice
    {
        internal readonly byte[] Data;
        internal readonly int Offset, Count;
        public ByteSlice(byte[] data, int offset, int count)
        { if (offset < 0 || count < 0 || offset > data.Length - count) throw new ArgumentOutOfRangeException(); Data = data; Offset = offset; Count = count; }
        public bool SequenceEqual(byte[] other) { return SequenceEqual(new ByteSlice(other, 0, other.Length)); }
        public bool SequenceEqual(ByteSlice other)
        { if (Count != other.Count) return false; for (int i = 0; i < Count; i++) if (Data[Offset+i] != other.Data[other.Offset+i]) return false; return true; }
        public void CopyTo(byte[] target) { Array.Copy(Data, Offset, target, 0, Count); }
    }
    public static class BinaryPrimitives
    {
        public static uint ReadUInt32LittleEndian(ByteSlice b) { if (b.Count < 4) throw new ArgumentException(); return (uint)(b.Data[b.Offset] | b.Data[b.Offset+1]<<8 | b.Data[b.Offset+2]<<16 | b.Data[b.Offset+3]<<24); }
        public static ushort ReadUInt16LittleEndian(ByteSlice b) { if (b.Count < 2) throw new ArgumentException(); return (ushort)(b.Data[b.Offset] | b.Data[b.Offset+1]<<8); }
        public static void WriteUInt32LittleEndian(ByteSlice b, uint value) { if (b.Count < 4) throw new ArgumentException(); for (int i=0;i<4;i++) b.Data[b.Offset+i]=(byte)(value>>(8*i)); }
    }
    public static class Extensions
    {
        public static ByteSlice AsSpan(this byte[] data, int offset) { return new ByteSlice(data, offset, data.Length-offset); }
        public static ByteSlice AsSpan(this byte[] data, int offset, int count) { return new ByteSlice(data, offset, count); }
        public static void ReadExactly(this Stream stream, byte[] data)
        { int position=0; while (position<data.Length) { int n=stream.Read(data,position,data.Length-position); if(n==0) throw new EndOfStreamException("A source file is incomplete or was disconnected."); position+=n; } }
        public static int Read(this Stream stream, byte[] data) { return stream.Read(data,0,data.Length); }
        public static void Write(this Stream stream, byte[] data) { stream.Write(data,0,data.Length); }
        public static bool TryAdd<K,V>(this Dictionary<K,V> dict,K key,V value) { if(dict.ContainsKey(key))return false; dict.Add(key,value);return true; }
        public static bool TryPop<T>(this Stack<T> stack,out T value) { if(stack.Count==0){value=default(T);return false;}value=stack.Pop();return true; }
        public static void Deconstruct<K,V>(this KeyValuePair<K,V> pair,out K key,out V value) { key=pair.Key;value=pair.Value; }
    }
    public static class LegacyPath
    {
        public static char DirectorySeparatorChar { get { return System.IO.Path.DirectorySeparatorChar; } }
        public static string Combine(params string[] parts) { return System.IO.Path.Combine(parts); }
        public static string GetFullPath(string p) { return System.IO.Path.GetFullPath(p); }
        public static string GetDirectoryName(string p) { return System.IO.Path.GetDirectoryName(p); }
        public static string GetFileName(string p) { return System.IO.Path.GetFileName(p); }
        public static string GetPathRoot(string p) { return System.IO.Path.GetPathRoot(p); }
        public static bool IsPathRooted(string p) { return System.IO.Path.IsPathRooted(p); }
        public static bool EndsInDirectorySeparator(string p) { return p.EndsWith("\\") || p.EndsWith("/"); }
        public static string TrimEndingDirectorySeparator(string p) { return p.Length > GetPathRoot(p).Length ? p.TrimEnd('\\','/') : p; }
    }
    public static class LegacyFile
    {
        public static bool Exists(string p) { return System.IO.File.Exists(p); }
        public static FileStream OpenRead(string p) { return System.IO.File.OpenRead(p); }
        public static byte[] ReadAllBytes(string p) { return System.IO.File.ReadAllBytes(p); }
        public static FileAttributes GetAttributes(string p) { return System.IO.File.GetAttributes(p); }
        public static void Delete(string p) { System.IO.File.Delete(p); }
        public static void Move(string a,string b) { System.IO.File.Move(a,b); }
        public static void Move(string a,string b,bool overwrite)
        {
            if (!overwrite || !System.IO.File.Exists(b))
            {
                System.IO.File.Move(a, b);
                return;
            }
            System.IO.File.Replace(a, b, null);
        }
    }
}
