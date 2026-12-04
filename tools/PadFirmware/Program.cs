// Board extraction adapter for the pinned UEFIReader parser. Keep all original
// sections, including multiple RAW sections which the stock extractor rejects.
using System.Collections;
using System.Reflection;
using System.Security.Cryptography;
using System.Text.Json;

if (args.Length != 3)
    throw new ArgumentException("Usage: PadFirmware UEFIReader.dll stock-uefi.img output-directory");
var assembly = Assembly.LoadFrom(Path.GetFullPath(args[0]));
var type = assembly.GetType("UEFIReader.UEFI", throwOnError: true)!;
const BindingFlags flags = BindingFlags.Instance | BindingFlags.Public | BindingFlags.NonPublic;
var image = File.ReadAllBytes(args[1]);
var reader = Activator.CreateInstance(type, flags, null, new object[] { image }, null)!;
var output = Path.GetFullPath(args[2]);
Directory.CreateDirectory(output);
object? Field(object value, string name) => value.GetType().GetField(name, flags)!.GetValue(value);
string Hash(byte[] bytes) => Convert.ToHexString(SHA256.HashData(bytes)).ToLowerInvariant();
var modules = new List<object>();
int ordinal = 0;
foreach (var element in (IEnumerable)Field(reader, "EFIs")!) {
    var guid = (Guid)Field(element, "Guid")!;
    var moduleType = (string?)Field(element, "Type") ?? "";
    var sections = ((IEnumerable?)Field(element, "SectionElements"))?.Cast<object>().ToArray() ?? Array.Empty<object>();
    var directory = Path.Combine(output, guid.ToString(), (ordinal++).ToString("D4"));
    Directory.CreateDirectory(directory);
    var data = new List<object>();
    var paths = new List<string>();
    string ui = "";
    var counts = new Dictionary<string, int>();
    var binaries = new List<(string type, string name)>();
    foreach (var section in sections) {
        var sectionType = (string?)Field(section, "Type") ?? "UNKNOWN";
        var bytes = (byte[]?)Field(section, "DecompressedImage");
        if (sectionType == "UI") ui = (string?)Field(section, "Name") ?? ui;
        if (bytes == null) continue;
        var embedded = (string[]?)type.GetMethod("TryGetFilePath", flags)!.Invoke(reader, new object[] { bytes });
        if (embedded != null) paths.AddRange(embedded);
        counts.TryGetValue(sectionType, out int index);
        counts[sectionType] = index + 1;
        var extension = sectionType switch { "PE32" => "efi", "DXE_DEPEX" => "depex", _ => sectionType.ToLowerInvariant() };
        if (extension.Any(c => !char.IsAsciiLetterOrDigit(c) && c != '_'))
            throw new InvalidDataException("Unexpected section type");
        var filename = $"section-{index:D2}.{extension}";
        File.WriteAllBytes(Path.Combine(directory, filename), bytes);
        data.Add(new { type = sectionType, file = Path.GetRelativePath(output, Path.Combine(directory, filename)), bytes = bytes.Length, sha256 = Hash(bytes) });
        if (sectionType != "UI") binaries.Add((sectionType, filename));
    }
    string? modulePath = null;
    string name = ui;
    if (paths.Count > 0) {
        var parts = paths[0].Replace('\\', '/').Split('/');
        if (parts.Length >= 3) {
            name = parts[^3];
            modulePath = string.Join('/', parts[..^3].Append(name + ".inf"));
            if (modulePath.StartsWith('/') || modulePath.Split('/').Any(p => p == ".." || p.Contains(':')))
                modulePath = null;
        }
    }
    if (name.Length == 0) name = guid.ToString();
    string infType = moduleType switch {
        "APPLICATION" => "UEFI_APPLICATION", "DRIVER" => "DXE_DRIVER",
        "SECURITY_CORE" => "SEC", _ => moduleType.ToUpperInvariant()
    };
    if (binaries.Any(b => b.type == "PE32" || b.type == "TE")) {
        var inf = new List<string> {
            "# Extracted from this OPD2404's stock UEFI; original sections are unchanged.",
            "[Defines]", "  INF_VERSION = 0x0001001B", $"  BASE_NAME = {name}",
            $"  FILE_GUID = {guid.ToString().ToUpperInvariant()}", $"  MODULE_TYPE = {infType}",
            "  VERSION_STRING = 1.0", "", "[Binaries.AARCH64]"
        };
        inf.AddRange(binaries.Select(b => $"  {b.type}|{b.name}|*"));
        File.WriteAllLines(Path.Combine(directory, "module.inf"), inf);
    }
    modules.Add(new { guid, type = moduleType, name, ui, module_path = modulePath,
                      directory = Path.GetRelativePath(output, directory), sections = data });
}
var report = new {
    stock_image_sha256 = Hash(image),
    parser_assembly_sha256 = Hash(File.ReadAllBytes(args[0])),
    firmware_build = (string?)Field(reader, "BuildId"),
    module_count = modules.Count, modules
};
File.WriteAllText(Path.Combine(output, "index.json"), JsonSerializer.Serialize(report, new JsonSerializerOptions { WriteIndented = true }));
Console.WriteLine($"Extracted {modules.Count} firmware records with original per-section hashes.");
