// SPDX-License-Identifier: LicenseRef-macOpenVM-Source-1.0
import BackendAPI
import CryptoKit
import Darwin
import Foundation

public enum QemuCreationResourceRole: String, Codable, CaseIterable, Sendable {
  case qemu, swtpm, firmware, enUsKeymap
}

/// Expected bytes approved independently by the caller/code review, never by saved VM metadata.
public struct ReviewedQemuResource: Equatable, Sendable {
  public let role: QemuCreationResourceRole
  public let url: URL
  public let byteCount: UInt64
  public let sha256: String

  public init(role: QemuCreationResourceRole, url: URL, byteCount: UInt64, sha256: String) {
    self.role = role
    self.url = url
    self.byteCount = byteCount
    self.sha256 = sha256
  }
}

/// Creation binding for the reviewed offline ARM64 Windows evaluation profile.
/// This does not close Homebrew dylib/dependency, release, or Windows-health qualification.
public struct ReviewedQemuCreationResources: Equatable, Sendable {
  public static let profile = "experimental-windows-arm64-offline-v1"
  public static let minimumHostMajorVersion = 27
  // Accelerated Windows uses the 4 KiB Hypervisor.framework IPA granule.
  static let minimumBundledHostMajorVersion = 26
  public let resources: [ReviewedQemuResource]
  public let uefiVariablesTemplate: Data
  public var secureBootEnabled: Bool { !uefiVariablesTemplate.isEmpty }
  let requiredHostMajorVersion: Int
  let legacyBundleIdentity: [ReviewedQemuResource]?

  package static func advertisedHostMajorVersion(in bundle: Bundle) -> Int {
    guard bundle.object(forInfoDictionaryKey: "MVOHasWindowsRuntime") as? Bool == true,
      let major = bundle.object(forInfoDictionaryKey: "MVOWindowsRuntimeHostMajor") as? Int,
      (minimumBundledHostMajorVersion...65535).contains(major)
    else { return minimumHostMajorVersion }
    return major
  }

  public init(resources: [ReviewedQemuResource], uefiVariablesTemplate: Data = Data()) throws {
    try self.init(
      resources: resources, uefiVariablesTemplate: uefiVariablesTemplate, legacyBundleIdentity: nil)
  }

  init(
    resources: [ReviewedQemuResource], uefiVariablesTemplate: Data = Data(),
    legacyBundleIdentity: [ReviewedQemuResource]?,
    requiredHostMajorVersion: Int = Self.minimumHostMajorVersion
  ) throws {
    guard resources.count == QemuCreationResourceRole.allCases.count,
      Set(resources.map(\.role)) == Set(QemuCreationResourceRole.allCases),
      Set(resources.map { $0.url.path }).count == resources.count,
      uefiVariablesTemplate.isEmpty
        || (legacyBundleIdentity != nil && QemuWindowsSecureBoot.matchesSeed(uefiVariablesTemplate))
    else { throw qemuCreationFailure(.invalidConfiguration) }
    for resource in resources { try QemuCreationResourceIO.validateDescription(resource) }
    var ordered: [ReviewedQemuResource] = []
    for role in QemuCreationResourceRole.allCases {
      guard let resource = resources.first(where: { $0.role == role }) else {
        throw qemuCreationFailure(.invalidConfiguration)
      }
      ordered.append(resource)
    }
    self.resources = ordered
    self.uefiVariablesTemplate = uefiVariablesTemplate
    self.requiredHostMajorVersion = requiredHostMajorVersion
    self.legacyBundleIdentity = legacyBundleIdentity
  }

  public func resource(_ role: QemuCreationResourceRole) throws -> ReviewedQemuResource {
    guard let resource = resources.first(where: { $0.role == role }) else {
      throw qemuCreationFailure(.invalidConfiguration)
    }
    return resource
  }

  public func verifyResourceFiles() throws {
    for resource in resources { try QemuCreationResourceIO.verify(resource) }
  }
}

enum QemuWindowsSecureBoot {
  static let filename = "windows-secure-boot.json"
  static let seedBytes: UInt64 = 18_446
  // Microsoft ARM64 LegacyFirmwareDefaults v1.7.2, encoded by the fixture builder.
  static let seedSHA256 = "3ac78c5c1963e58d8c32006ca985648aed345f8b224d0539adaff18a9f03275d"

  static func matchesSeed(_ bytes: Data) -> Bool {
    bytes.count == seedBytes && QemuPlatformIdentityCodec.digest(bytes) == seedSHA256
  }

  @discardableResult static func validateStore(_ bytes: Data) throws -> Int {
    guard let store = try? JSONDecoder().decode(Store.self, from: bytes), store.version == 2 else {
      throw registeredQemuFailure()
    }
    // QEMU's force-secure-boot still requires an enrolled platform key. Allow
    // authenticated updates to these databases while rejecting a lost store.
    for (name, guid) in requiredDatabases {
      let entries = store.variables.filter { $0.name == name && $0.guid.lowercased() == guid }
      guard entries.count == 1, let entry = entries.first, entry.attr == 0x27,
        hasSignatureEntries(entry.data)
      else { throw registeredQemuFailure() }
    }
    return store.variables.count
  }

  static func countVariables(_ bytes: Data) throws -> (total: Int, nonSecureBoot: Int) {
    if bytes.isEmpty { return (0, 0) }
    guard let store = try? JSONDecoder().decode(Store.self, from: bytes), store.version == 2 else {
      throw registeredQemuFailure()
    }
    let preserved = store.variables.filter { !isManagedSecureBootVariable($0) }.count
    return (store.variables.count, preserved)
  }

  static func mergeSeed(
    _ seed: Data, into existing: Data
  ) throws -> (data: Data, preservedCount: Int, totalCount: Int) {
    guard matchesSeed(seed),
      let seedStore = try? JSONDecoder().decode(Store.self, from: seed),
      seedStore.version == 2
    else { throw registeredQemuFailure() }

    let existingVariables: [Store.Variable]
    if existing.isEmpty {
      existingVariables = []
    } else {
      guard let parsed = try? JSONDecoder().decode(Store.self, from: existing),
        parsed.version == 2
      else { throw registeredQemuFailure() }
      existingVariables = parsed.variables
    }

    let preserved = existingVariables.filter { !isManagedSecureBootVariable($0) }
    let mergedVariables = preserved + seedStore.variables
    let mergedStore = Store(version: 2, variables: mergedVariables)
    let encoder = JSONEncoder()
    encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
    var encoded = try encoder.encode(mergedStore)
    encoded.append(0x0a)
    guard encoded.count <= 1_048_576, estimatedStorageBytes(mergedVariables) <= 262_144 else {
      throw registeredQemuFailure()
    }
    try validateStore(encoded)
    return (encoded, preserved.count, mergedVariables.count)
  }

  private static let requiredDatabases: [(String, String)] = [
    ("PK", "8be4df61-93ca-11d2-aa0d-00e098032b8c"),
    ("KEK", "8be4df61-93ca-11d2-aa0d-00e098032b8c"),
    ("db", "d719b2cb-3d3a-4596-a3bc-dad00e67656f"),
    ("dbx", "d719b2cb-3d3a-4596-a3bc-dad00e67656f"),
  ]

  private static let managedSecureBootKeys: Set<String> = [
    "PK|8be4df61-93ca-11d2-aa0d-00e098032b8c",
    "KEK|8be4df61-93ca-11d2-aa0d-00e098032b8c",
    "db|d719b2cb-3d3a-4596-a3bc-dad00e67656f",
    "dbx|d719b2cb-3d3a-4596-a3bc-dad00e67656f",
    "SecureBootEnable|f0a30bc7-af08-4556-99c4-001009c93a44",
    "CustomMode|c076ec0c-7028-4399-a072-71ee5c448b9f",
    "SetupMode|8be4df61-93ca-11d2-aa0d-00e098032b8c",
    "SecureBoot|8be4df61-93ca-11d2-aa0d-00e098032b8c",
    "VendorKeys|8be4df61-93ca-11d2-aa0d-00e098032b8c",
    "VendorKeysNv|8be4df61-93ca-11d2-aa0d-00e098032b8c",
  ]

  private static func isManagedSecureBootVariable(_ variable: Store.Variable) -> Bool {
    managedSecureBootKeys.contains("\(variable.name)|\(variable.guid.lowercased())")
  }

  private static func estimatedStorageBytes(_ variables: [Store.Variable]) -> Int {
    // Matches QEMU's uefi_vars_update_storage accounting (struct overhead + UCS-2 name + data + digest).
    variables.reduce(0) { total, variable in
      let nameBytes = (variable.name.utf16.count + 1) * 2
      let dataBytes = variable.data.utf8.count / 2
      let digestBytes = (variable.digest?.utf8.count ?? 0) / 2
      return total + 96 + nameBytes + dataBytes + digestBytes
    }
  }

  private static func hasSignatureEntries(_ hex: String) -> Bool {
    let text = Array(hex.utf8)
    guard text.count >= 56, text.count.isMultiple(of: 2) else { return false }
    var bytes = [UInt8]()
    bytes.reserveCapacity(text.count / 2)
    for index in stride(from: 0, to: text.count, by: 2) {
      guard let high = hexDigit(text[index]), let low = hexDigit(text[index + 1]) else {
        return false
      }
      bytes.append(high * 16 + low)
    }
    var offset = 0
    while offset < bytes.count {
      guard bytes.count - offset >= 28 else { return false }
      let length = littleEndianUInt32(bytes, at: offset + 16)
      let header = littleEndianUInt32(bytes, at: offset + 20)
      let entry = littleEndianUInt32(bytes, at: offset + 24)
      guard length >= 28, length <= bytes.count - offset, header <= length - 28 else {
        return false
      }
      let entries = length - 28 - header
      guard entry > 16, entries >= entry, entries.isMultiple(of: entry) else { return false }
      offset += length
    }
    return true
  }

  private static func hexDigit(_ value: UInt8) -> UInt8? {
    switch value {
    case 48...57: return value - 48
    case 65...70: return value - 55
    case 97...102: return value - 87
    default: return nil
    }
  }

  private static func littleEndianUInt32(_ bytes: [UInt8], at offset: Int) -> Int {
    Int(bytes[offset]) | Int(bytes[offset + 1]) << 8 | Int(bytes[offset + 2]) << 16
      | Int(bytes[offset + 3]) << 24
  }

  private struct Store: Codable {
    struct Variable: Codable {
      let name: String
      let guid: String
      let attr: UInt32
      let data: String
      let time: String?
      let digest: String?
    }

    let version: Int
    let variables: [Variable]
  }
}

/// Saved data is provenance only. Admission requires the independently reviewed bundle and VM.
public enum QemuPlatformIdentityCodec {
  public static let maximumBytes = 8192
  public static let filename = "qemu-platform.json"
  public static let variablesFilename = "uefi-vars.json"
  public static let tpmDirectory = "tpm-state"
  private static let bundledProfile = "windows-arm64-virt-11.1-v2"

  public static func encode(
    for configuration: VMConfiguration, resources: ReviewedQemuCreationResources
  ) throws -> Data {
    try encode(
      for: configuration, resources: resources, variablesTemplate: resources.uefiVariablesTemplate)
  }

  private static func encode(
    for configuration: VMConfiguration, resources: ReviewedQemuCreationResources,
    variablesTemplate: Data
  ) throws -> Data {
    guard configuration.guest == .windows11, configuration.backend == .qemuHVF,
      configuration.architecture == .arm64, configuration.boot == .efi
    else { throw qemuCreationFailure(.invalidConfiguration) }
    let portable = resources.legacyBundleIdentity != nil
    let bound = portable ? [try resources.resource(.firmware)] : resources.resources
    let record = record(
      portable: portable, configuration: configuration, variablesTemplate: variablesTemplate,
      bound: bound.map {
        Resource(
          role: $0.role, path: portable ? nil : $0.url.path, byteCount: $0.byteCount,
          sha256: $0.sha256)
      })
    return try encode(record)
  }

  private static func record(
    portable: Bool, configuration: VMConfiguration, variablesTemplate: Data,
    bound: [Resource]
  ) -> Record {
    // Keep the canonical VM identity stable across changes to host compatibility.
    Record(
      schemaVersion: portable ? 2 : 1, vmID: configuration.id,
      profile: portable ? bundledProfile : ReviewedQemuCreationResources.profile,
      minimumHostMajorVersion: ReviewedQemuCreationResources.minimumHostMajorVersion,
      resources: bound, variablesFilename: variablesFilename,
      variablesTemplateByteCount: variablesTemplate.count,
      variablesTemplateSHA256: digest(variablesTemplate), tpmDirectory: tpmDirectory)
  }

  private static func encode(_ record: Record) throws -> Data {
    let encoder = JSONEncoder()
    encoder.outputFormatting = [.sortedKeys]
    let bytes = try encoder.encode(record)
    guard bytes.count <= maximumBytes else { throw qemuCreationFailure(.invalidConfiguration) }
    return bytes
  }

  /// Exact canonical bytes reject unknown/duplicate keys and arbitrary nested input
  /// without constructing an untrusted object graph or deriving resource authority.
  /// A successful result records whether this VM was created with Secure Boot.
  @discardableResult public static func validate(
    _ data: Data, for configuration: VMConfiguration,
    resources: ReviewedQemuCreationResources
  ) throws -> Bool {
    guard !data.isEmpty, data.count <= maximumBytes else {
      throw qemuCreationFailure(.corruptMetadata)
    }
    if data == (try encode(for: configuration, resources: resources)) {
      return resources.secureBootEnabled
    }
    if resources.secureBootEnabled,
      data == (try encode(for: configuration, resources: resources, variablesTemplate: Data()))
    {
      return false
    }
    // Checkout paths in an older VM are provenance. Reconstruct its canonical
    // record with independently pinned digests and launch only bundled images.
    guard let legacy = resources.legacyBundleIdentity, !legacy.isEmpty,
      let previous = try? JSONDecoder().decode(Record.self, from: data),
      previous.schemaVersion == 1, previous.resources.count == legacy.count
    else { throw qemuCreationFailure(.corruptMetadata) }
    let bound = try zip(legacy, previous.resources).map { expected, saved in
      guard let path = saved.path, path.hasPrefix("/"),
        QemuCreationLocalPath.isValid(URL(fileURLWithPath: path), maximumBytes: 4096)
      else { throw qemuCreationFailure(.corruptMetadata) }
      return Resource(
        role: expected.role, path: path, byteCount: expected.byteCount, sha256: expected.sha256)
    }
    let reproduced = record(
      portable: false, configuration: configuration, variablesTemplate: Data(), bound: bound)
    guard data == (try encode(reproduced)) else { throw qemuCreationFailure(.corruptMetadata) }
    return false
  }

  private struct Record: Codable {
    let schemaVersion: Int
    let vmID: UUID
    let profile: String
    let minimumHostMajorVersion: Int
    let resources: [Resource]
    let variablesFilename: String
    let variablesTemplateByteCount: Int
    let variablesTemplateSHA256: String
    let tpmDirectory: String
  }

  private struct Resource: Codable {
    let role: QemuCreationResourceRole
    let path: String?
    let byteCount: UInt64
    let sha256: String
  }

  fileprivate static func digest(_ data: Data) -> String {
    SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
  }
}

/// Lexical admission is independent of whether the path already exists.
/// Foundation standardization can rewrite /private/tmp to the /tmp symlink;
/// actual ancestry is checked separately without following symbolic links.
enum QemuCreationLocalPath {
  static func isValid(_ url: URL, maximumBytes: Int) -> Bool {
    let path = url.path
    let components = path.split(separator: "/", omittingEmptySubsequences: false)
    return url.isFileURL && (url.host == nil || url.host == "" || url.host == "localhost")
      && url.user == nil && url.password == nil && url.query == nil && url.fragment == nil
      && path.hasPrefix("/") && path.utf8.count <= maximumBytes
      && !path.unicodeScalars.contains(where: CharacterSet.controlCharacters.contains)
      && components.dropFirst().allSatisfy { !$0.isEmpty && $0 != "." && $0 != ".." }
  }
}

enum QemuCreationResourceIO {
  static func validateDescription(_ resource: ReviewedQemuResource) throws {
    let url = resource.url
    let maximum: UInt64 =
      resource.role == .enUsKeymap ? 1_048_576 : resource.role == .swtpm ? 16_777_216 : 134_217_728
    guard QemuCreationLocalPath.isValid(url, maximumBytes: 2048),
      resource.byteCount > 0, resource.byteCount <= maximum, resource.sha256.utf8.count == 64,
      resource.sha256.utf8.allSatisfy({ (48...57).contains($0) || (97...102).contains($0) })
    else { throw qemuCreationFailure(.invalidConfiguration) }
  }

  static func verify(_ resource: ReviewedQemuResource) throws {
    try validateDescription(resource)
    var ancestor = ""
    for component in resource.url.path.split(separator: "/").dropLast() {
      ancestor += "/" + component
      var info = stat()
      guard lstat(ancestor, &info) == 0, info.st_mode & S_IFMT == S_IFDIR else {
        throw qemuCreationFailure(.storage)
      }
    }
    let descriptor = open(resource.url.path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
    guard descriptor >= 0 else { throw qemuCreationFailure(.storage) }
    defer { close(descriptor) }
    var before = stat()
    guard fstat(descriptor, &before) == 0, safe(before),
      before.st_size >= 0, UInt64(before.st_size) == resource.byteCount,
      (resource.role != .qemu && resource.role != .swtpm) || before.st_mode & 0o111 != 0
    else { throw qemuCreationFailure(.storage) }
    let handle = FileHandle(fileDescriptor: descriptor, closeOnDealloc: false)
    var hasher = SHA256()
    var count: UInt64 = 0
    do {
      while let data = try handle.read(upToCount: 1_048_576), !data.isEmpty {
        count += UInt64(data.count)
        guard count <= resource.byteCount else { throw qemuCreationFailure(.storage) }
        hasher.update(data: data)
      }
    } catch { throw qemuCreationFailure(.storage) }
    let actual = hasher.finalize().map { String(format: "%02x", $0) }.joined()
    var after = stat()
    var named = stat()
    guard count == resource.byteCount, actual == resource.sha256,
      fstat(descriptor, &after) == 0, lstat(resource.url.path, &named) == 0,
      stable(before, after), stable(after, named)
    else { throw qemuCreationFailure(.storage) }
  }

  private static func safe(_ info: stat) -> Bool {
    info.st_mode & S_IFMT == S_IFREG && info.st_nlink == 1
      && (info.st_uid == geteuid() || info.st_uid == 0) && info.st_mode & 0o022 == 0
  }

  private static func stable(_ before: stat, _ after: stat) -> Bool {
    safe(after) && before.st_dev == after.st_dev && before.st_ino == after.st_ino
      && before.st_size == after.st_size && before.st_mode == after.st_mode
      && before.st_uid == after.st_uid && before.st_gid == after.st_gid
      && before.st_nlink == after.st_nlink
      && before.st_mtimespec.tv_sec == after.st_mtimespec.tv_sec
      && before.st_mtimespec.tv_nsec == after.st_mtimespec.tv_nsec
      && before.st_ctimespec.tv_sec == after.st_ctimespec.tv_sec
      && before.st_ctimespec.tv_nsec == after.st_ctimespec.tv_nsec
  }
}

func qemuCreationFailure(_ code: VMError.Code) -> VMError {
  VMError(
    code, "The reviewed QEMU creation inputs or new identity could not be confirmed.",
    recovery: "Preserve partial new files and reviewed resources; inspect before retrying.")
}
