// SPDX-License-Identifier: Apache-2.0
import BackendAPI
import CryptoKit
import Darwin
import Foundation
import Testing
import VMCore
import VMStorage

@testable import Qemu

private let qemuCreationHost = HostResources(cpuCount: 8, memoryBytes: 16 << 30)
private let qemuSecureBootSeedURL = URL(fileURLWithPath: #filePath)
  .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
  .appendingPathComponent(
    "build/macOpenVM.app/Contents/Resources/WindowsRuntime/windows-secure-boot.json")

/// These are independently hashed file fixtures, never executable/firmware or
/// installation-image qualification. No process API is used by this suite.
private struct QemuCreationFixture {
  let root: URL
  let configuration: VMConfiguration
  let resources: ReviewedQemuCreationResources

  init() throws {
    root = URL(fileURLWithPath: "/private/tmp", isDirectory: true)
      .appendingPathComponent("macOpenVM-qemu-creation-\(UUID().uuidString)")
    try FileManager.default.createDirectory(
      at: root, withIntermediateDirectories: false, attributes: [.posixPermissions: 0o700])
    var rows: [ReviewedQemuResource] = []
    for role in QemuCreationResourceRole.allCases {
      let path = root.appendingPathComponent(role.rawValue)
      let bytes = Data("Independent dummy resource: \(role.rawValue)\n".utf8)
      try bytes.write(to: path, options: .withoutOverwriting)
      try FileManager.default.setAttributes(
        [.posixPermissions: role == .qemu || role == .swtpm ? 0o700 : 0o600],
        ofItemAtPath: path.path)
      rows.append(
        ReviewedQemuResource(
          role: role, url: path, byteCount: UInt64(bytes.count), sha256: qemuFixtureDigest(bytes)))
    }
    resources = try ReviewedQemuCreationResources(resources: rows)
    let media = root.appendingPathComponent("file-only-media.iso")
    try Data("Regular file only; never an OS image claim.\n".utf8).write(to: media)
    var value = VMConfiguration(
      name: "File-only Windows fixture", guest: .windows11, backend: .qemuHVF,
      cpuCount: 2, memoryBytes: 4 << 30, diskBytes: 64 << 30)
    value.installationMedia = media.path
    configuration = value
  }

  func close() { try? FileManager.default.removeItem(at: root) }
}

private func qemuFixtureDigest(_ data: Data) -> String {
  SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
}

private struct QemuFileIdentity: Equatable {
  let device: UInt64
  let inode: UInt64
  let mode: UInt16
  let links: UInt16
  let size: Int64
  init(_ path: URL) throws {
    var info = stat()
    guard lstat(path.path, &info) == 0 else { throw POSIXError(.ENOENT) }
    device = UInt64(info.st_dev)
    inode = UInt64(info.st_ino)
    mode = info.st_mode
    links = info.st_nlink
    size = info.st_size
  }
}

@MainActor private final class QemuCreationWitness {
  var heldActualWriter = false
  var registrationWasAbsent = false
}

/// Delegation uses the real public platform. Only observation of the Core-owned
/// writer/commit ordering is injected, without creating a backend or child.
@MainActor private struct WitnessQemuPlatform: VMCreationPlatform {
  let backend = BackendID.qemuHVF
  let actual: QemuCreationPlatform
  let witness: QemuCreationWitness
  func validateHost(for configuration: VMConfiguration) throws {
    try actual.validateHost(for: configuration)
  }
  func createIdentity(for configuration: VMConfiguration, in directory: URL) throws
    -> CreatedPlatformIdentity
  {
    do {
      let unexpected = try VMLock(directory: directory, expectedVMID: configuration.id)
      withExtendedLifetime(unexpected) {}
    } catch let error as VMError { witness.heldActualWriter = error.code == .busy }
    witness.registrationWasAbsent =
      !FileManager.default.fileExists(
        atPath: directory.appendingPathComponent("configuration.json").path)
    return try actual.createIdentity(for: configuration, in: directory)
  }
}

@Suite(.serialized) @MainActor struct QemuCreationTests {
  @Test(arguments: [2, 3])
  func smallInjectedHostsCannotAdmitTheWindowsCPUAllocation(cpuCount: Int) throws {
    let fixture = try QemuCreationFixture()
    defer { fixture.close() }
    do {
      try QemuCreationPlatform.validateConfiguration(
        fixture.configuration, host: HostResources(cpuCount: cpuCount, memoryBytes: 16 << 30),
        operatingSystemMajor: 27)
      Issue.record("An undersized host admitted the Windows CPU allocation.")
    } catch let error as VMError {
      #expect(error.code == .invalidConfiguration)
      #expect(error.message == "CPU allocation must leave host capacity.")
    }
    try QemuCreationPlatform.validateConfiguration(
      fixture.configuration, host: HostResources(cpuCount: 4, memoryBytes: 8 << 30),
      operatingSystemMajor: 27)
  }

  @Test func explicitResourceBundleRejectsDuplicateRolesAliasesAndNonemptyVariables() throws {
    let fixture = try QemuCreationFixture()
    defer { fixture.close() }
    let rows = fixture.resources.resources
    #expect(throws: VMError.self) {
      try ReviewedQemuCreationResources(resources: Array(rows.dropLast()))
    }
    #expect(throws: VMError.self) {
      try ReviewedQemuCreationResources(resources: Array(rows.dropLast()) + [rows[0]])
    }
    var aliased = rows
    aliased[1] = ReviewedQemuResource(
      role: rows[1].role, url: rows[0].url, byteCount: rows[0].byteCount, sha256: rows[0].sha256)
    #expect(throws: VMError.self) { try ReviewedQemuCreationResources(resources: aliased) }
    #expect(throws: VMError.self) {
      try ReviewedQemuCreationResources(resources: rows, uefiVariablesTemplate: Data("{}".utf8))
    }
    var bad = rows
    bad[0] = ReviewedQemuResource(
      role: rows[0].role, url: rows[0].url, byteCount: 0, sha256: rows[0].sha256)
    #expect(throws: VMError.self) { try ReviewedQemuCreationResources(resources: bad) }
    bad[0] = ReviewedQemuResource(
      role: rows[0].role, url: rows[0].url, byteCount: rows[0].byteCount,
      sha256: String(repeating: "f", count: 63))
    #expect(throws: VMError.self) { try ReviewedQemuCreationResources(resources: bad) }
  }

  @Test func secureBootRequiresTheEnrolledSignatureDatabases() throws {
    let global = "8be4df61-93ca-11d2-aa0d-00e098032b8c"
    let imageDatabase = "d719b2cb-3d3a-4596-a3bc-dad00e67656f"
    let signatureList =
      String(repeating: "00", count: 16) + "2d0000000000000011000000"
      + String(repeating: "11", count: 17)
    let variables: [[String: Any]] = [
      ("PK", global), ("KEK", global), ("db", imageDatabase),
      ("dbx", imageDatabase),
    ]
    .map { ["name": $0.0, "guid": $0.1, "attr": 0x27, "data": signatureList] }
    func store(_ entries: [[String: Any]]) throws -> Data {
      try JSONSerialization.data(withJSONObject: ["version": 2, "variables": entries])
    }
    try QemuWindowsSecureBoot.validateStore(store(variables))
    #expect(throws: VMError.self) { try QemuWindowsSecureBoot.validateStore(Data()) }
    #expect(throws: VMError.self) {
      try QemuWindowsSecureBoot.validateStore(store(Array(variables.dropFirst())))
    }
    #expect(throws: VMError.self) {
      try QemuWindowsSecureBoot.validateStore(store(variables + [variables[0]]))
    }
    var damaged = variables
    damaged[0]["data"] = String(repeating: "00", count: 45)
    #expect(throws: VMError.self) { try QemuWindowsSecureBoot.validateStore(store(damaged)) }
  }

  @Test(arguments: [
    "bytes", "size", "symlink", "hardlink", "ancestor", "permissions", "not-executable",
  ])
  func reviewedBytesAreRecheckedFromActualFileAndNeverFromSavedClaims(kind: String) throws {
    let fixture = try QemuCreationFixture()
    defer { fixture.close() }
    try fixture.resources.verifyResourceFiles()
    let source = try fixture.resources.resource(.qemu)
    let original = try Data(contentsOf: source.url)
    switch kind {
    case "bytes":
      var changed = original
      changed[0] ^= 1
      try changed.write(to: source.url)
    case "size": try (original + Data("extra".utf8)).write(to: source.url)
    case "symlink":
      let saved = fixture.root.appendingPathComponent("external-source")
      try original.write(to: saved)
      try FileManager.default.removeItem(at: source.url)
      try FileManager.default.createSymbolicLink(at: source.url, withDestinationURL: saved)
    case "hardlink":
      try FileManager.default.linkItem(
        at: source.url, to: fixture.root.appendingPathComponent("source-alias"))
    case "ancestor":
      let directory = fixture.root.appendingPathComponent("indirect")
      try FileManager.default.createSymbolicLink(at: directory, withDestinationURL: fixture.root)
      var rows = fixture.resources.resources
      rows[0] = ReviewedQemuResource(
        role: .qemu, url: directory.appendingPathComponent("qemu"),
        byteCount: source.byteCount, sha256: source.sha256)
      let indirect = try ReviewedQemuCreationResources(resources: rows)
      #expect(throws: VMError.self) { try indirect.verifyResourceFiles() }
      return
    case "permissions":
      try FileManager.default.setAttributes(
        [.posixPermissions: 0o720], ofItemAtPath: source.url.path)
    default:
      try FileManager.default.setAttributes(
        [.posixPermissions: 0o600], ofItemAtPath: source.url.path)
    }
    #expect(throws: VMError.self) { try fixture.resources.verifyResourceFiles() }
  }

  @Test func savedIdentityCannotMintResourceAuthorityOrCrossVMAndProfileBoundaries() throws {
    let trusted = try QemuCreationFixture()
    defer { trusted.close() }
    let other = try QemuCreationFixture()
    defer { other.close() }
    let bytes = try QemuPlatformIdentityCodec.encode(
      for: trusted.configuration, resources: trusted.resources)
    try QemuPlatformIdentityCodec.validate(
      bytes, for: trusted.configuration, resources: trusted.resources)
    let selfConsistentUntrustedClaims = try QemuPlatformIdentityCodec.encode(
      for: trusted.configuration, resources: other.resources)
    try QemuPlatformIdentityCodec.validate(
      selfConsistentUntrustedClaims, for: trusted.configuration, resources: other.resources)
    #expect(throws: VMError.self) {
      try QemuPlatformIdentityCodec.validate(
        selfConsistentUntrustedClaims, for: trusted.configuration, resources: trusted.resources)
    }
    var differentVM = trusted.configuration
    differentVM.id = UUID()
    #expect(throws: VMError.self) {
      try QemuPlatformIdentityCodec.validate(bytes, for: differentVM, resources: trusted.resources)
    }
    var differentProfile = trusted.configuration
    differentProfile.guest = .linux
    #expect(throws: VMError.self) {
      try QemuPlatformIdentityCodec.validate(
        bytes, for: differentProfile, resources: trusted.resources)
    }
    let text = try #require(String(data: bytes, encoding: .utf8))
    let invalid = [
      Data(), bytes + Data(" ".utf8),
      Data(("{\"schemaVersion\":1," + String(text.dropFirst())).utf8),
      Data(repeating: 0, count: QemuPlatformIdentityCodec.maximumBytes + 1),
    ]
    for value in invalid {
      #expect(throws: VMError.self) {
        try QemuPlatformIdentityCodec.validate(
          value, for: trusted.configuration, resources: trusted.resources)
      }
    }
  }

  @Test func hostAndConfigurationAdmissionRejectsUnsupportedInputsBeforePublication() throws {
    let fixture = try QemuCreationFixture()
    defer { fixture.close() }
    try QemuCreationPlatform.validateConfiguration(
      fixture.configuration, host: qemuCreationHost, operatingSystemMajor: 27)
    #expect(throws: VMError.self) {
      try QemuCreationPlatform.validateConfiguration(
        fixture.configuration, host: qemuCreationHost, operatingSystemMajor: 26)
    }
    let mutations: [(inout VMConfiguration) -> Void] = [
      { $0.guest = .linux }, { $0.backend = .appleVz }, { $0.architecture = .x8664 },
      { $0.network = .shared }, { $0.supportMedia = "/dummy.iso" }, { $0.kernel = "/dummy-kernel" },
      { $0.cpuCount = 1 }, { $0.memoryBytes = 2 << 30 }, { $0.diskBytes = 32 << 30 },
      { $0.diskFile = "UEFI-VARS.JSON" }, { $0.diskFile = "tpm-state" },
    ]
    for mutation in mutations {
      var changed = fixture.configuration
      mutation(&changed)
      #expect(throws: VMError.self) {
        try QemuCreationPlatform.validateConfiguration(
          changed, host: qemuCreationHost, operatingSystemMajor: 27)
      }
    }
  }

  @Test func bundledIdentitySurvivesRelocationAndReadsPreviousVMs() throws {
    let checkout = try QemuCreationFixture()
    defer { checkout.close() }
    let moved = try QemuCreationFixture()
    defer { moved.close() }
    let previous = try QemuPlatformIdentityCodec.encode(
      for: checkout.configuration, resources: checkout.resources)
    let bundled = try ReviewedQemuCreationResources(
      resources: moved.resources.resources, legacyBundleIdentity: checkout.resources.resources)
    let relocated = try ReviewedQemuCreationResources(
      resources: checkout.resources.resources, legacyBundleIdentity: checkout.resources.resources,
      requiredHostMajorVersion: 26)
    let created = try QemuPlatformIdentityCodec.encode(
      for: checkout.configuration, resources: bundled)
    try QemuPlatformIdentityCodec.validate(
      created, for: checkout.configuration, resources: relocated)
    try QemuPlatformIdentityCodec.validate(
      previous, for: checkout.configuration, resources: bundled)
    #expect(
      try QemuPlatformIdentityCodec.encode(for: checkout.configuration, resources: relocated)
        == created)
    try QemuCreationPlatform.validateConfiguration(
      checkout.configuration, host: qemuCreationHost, operatingSystemMajor: 26,
      requiredHostMajorVersion: relocated.requiredHostMajorVersion)
    #expect(throws: VMError.self) {
      try QemuCreationPlatform.validateConfiguration(
        checkout.configuration, host: qemuCreationHost, operatingSystemMajor: 25,
        requiredHostMajorVersion: relocated.requiredHostMajorVersion)
    }
    let text = try #require(String(data: previous, encoding: .utf8))
    let qemu = try checkout.resources.resource(.qemu)
    let modified = Data(
      text.replacingOccurrences(of: qemu.sha256, with: String(repeating: "a", count: 64)).utf8)
    #expect(throws: VMError.self) {
      try QemuPlatformIdentityCodec.validate(
        modified, for: checkout.configuration, resources: bundled)
    }
  }

  @Test func realCoreCreationHoldsWriterAndRegistersOnlyAfterPrivateIdentity() async throws {
    let fixture = try QemuCreationFixture()
    defer { fixture.close() }
    let destination = fixture.root.appendingPathComponent("new-vm")
    let witness = QemuCreationWitness()
    let platform = WitnessQemuPlatform(
      actual: QemuCreationPlatform(resources: fixture.resources, host: qemuCreationHost),
      witness: witness)
    if ProcessInfo.processInfo.operatingSystemVersion.majorVersion
      < ReviewedQemuCreationResources.minimumHostMajorVersion
    {
      await #expect(throws: VMError.self) {
        try await VMCreation().create(
          fixture.configuration, at: destination, platform: platform, host: qemuCreationHost)
      }
      #expect(!FileManager.default.fileExists(atPath: destination.path))
      return
    }
    try await VMCreation().create(
      fixture.configuration, at: destination, platform: platform, host: qemuCreationHost)
    #expect(witness.heldActualWriter && witness.registrationWasAbsent)
    let files = VMFiles()
    #expect(
      try ConfigurationCodec.decode(
        await files.readMetadata(at: destination.appendingPathComponent("configuration.json")))
        == fixture.configuration)
    let data = try await files.readMetadata(
      at: destination.appendingPathComponent(QemuPlatformIdentityCodec.filename))
    try QemuPlatformIdentityCodec.validate(
      data, for: fixture.configuration, resources: fixture.resources)
    #expect(
      try Data(
        contentsOf: destination.appendingPathComponent(QemuPlatformIdentityCodec.variablesFilename)
      ).isEmpty)
    let state = destination.appendingPathComponent(QemuPlatformIdentityCodec.tpmDirectory)
    #expect(try FileManager.default.contentsOfDirectory(atPath: state.path).isEmpty)
    #expect(try QemuFileIdentity(state).mode & 0o7777 == 0o700)
    #expect(await files.writerStatus(in: destination) == .available)
    #expect(
      !FileManager.default.fileExists(
        atPath: destination.appendingPathComponent("runtime.json").path))
    #expect(
      !FileManager.default.fileExists(
        atPath: destination.appendingPathComponent("runtime-intent.json").path))
    let registration = try await files.readMetadata(
      at: destination.appendingPathComponent("configuration.json"))
    let identity = try QemuFileIdentity(
      destination.appendingPathComponent(QemuPlatformIdentityCodec.filename))
    await #expect(throws: VMError.self) {
      try await VMCreation().create(
        fixture.configuration, at: destination, platform: platform, host: qemuCreationHost)
    }
    #expect(
      try await files.readMetadata(at: destination.appendingPathComponent("configuration.json"))
        == registration)
    #expect(
      try QemuFileIdentity(destination.appendingPathComponent(QemuPlatformIdentityCodec.filename))
        == identity)
  }

  @Test func freshVariablesAndEmptyPrivateDirectoriesAreIndependentBetweenVMs() async throws {
    let fixture = try QemuCreationFixture()
    defer { fixture.close() }
    let files = VMFiles()
    let record = try QemuPlatformIdentityCodec.encode(
      for: fixture.configuration, resources: fixture.resources)
    var second = fixture.configuration
    second.id = UUID()
    let secondRecord = try QemuPlatformIdentityCodec.encode(
      for: second, resources: fixture.resources)
    #expect(record != secondRecord)
    let firstDirectory = fixture.root.appendingPathComponent("first-files-only")
    let secondDirectory = fixture.root.appendingPathComponent("second-files-only")
    var held: [VMLock] = []
    for (directory, configuration, bytes) in [
      (firstDirectory, fixture.configuration, record),
      (secondDirectory, second, secondRecord),
    ] {
      try await files.createDirectory(directory)
      held.append(try VMLock(directory: directory, expectedVMID: configuration.id))
      try await files.createSparseDisk(
        at: directory.appendingPathComponent(configuration.diskFile), bytes: configuration.diskBytes
      )
      try QemuCreationIdentityIO.create(
        configuration: configuration, in: directory, variables: Data(), record: bytes)
    }
    let firstVariables = firstDirectory.appendingPathComponent(
      QemuPlatformIdentityCodec.variablesFilename)
    let secondVariables = secondDirectory.appendingPathComponent(
      QemuPlatformIdentityCodec.variablesFilename)
    let firstState = firstDirectory.appendingPathComponent(QemuPlatformIdentityCodec.tpmDirectory)
    let secondState = secondDirectory.appendingPathComponent(QemuPlatformIdentityCodec.tpmDirectory)
    #expect(try QemuFileIdentity(firstVariables).inode != QemuFileIdentity(secondVariables).inode)
    #expect(try QemuFileIdentity(firstState).inode != QemuFileIdentity(secondState).inode)
    // Arbitrary markers prove separate writable files/directories only. They are
    // not UEFI variable documents, TPM objects, guest keys or runtime evidence.
    try Data("file-only independent-write marker".utf8).write(to: firstVariables)
    try Data("file-only directory marker".utf8).write(
      to: firstState.appendingPathComponent("marker"))
    #expect(try Data(contentsOf: secondVariables).isEmpty)
    #expect(try FileManager.default.contentsOfDirectory(atPath: secondState.path).isEmpty)
    #expect(
      !FileManager.default.fileExists(
        atPath: firstDirectory.appendingPathComponent("configuration.json").path))
    #expect(
      !FileManager.default.fileExists(
        atPath: secondDirectory.appendingPathComponent("configuration.json").path))
    withExtendedLifetime(held) {}
  }

  @Test(arguments: [
    "registration", "disk-bytes", "disk-alias", "disk-permissions", "existing-variables",
  ])
  func occupiedOrNonblankNamespaceIsPreservedWithoutIdentityPublication(kind: String) async throws {
    let fixture = try QemuCreationFixture()
    defer { fixture.close() }
    let directory = fixture.root.appendingPathComponent("private-new-namespace")
    let files = VMFiles()
    try await files.createDirectory(directory)
    let lock = try VMLock(directory: directory, expectedVMID: fixture.configuration.id)
    let disk = directory.appendingPathComponent(fixture.configuration.diskFile)
    try await files.createSparseDisk(at: disk, bytes: fixture.configuration.diskBytes)
    var sentinel: URL?
    switch kind {
    case "registration": sentinel = directory.appendingPathComponent("configuration.json")
    case "disk-bytes":
      let handle = try FileHandle(forWritingTo: disk)
      try handle.write(contentsOf: Data("preserved nonblank disk marker".utf8))
      try handle.synchronize()
      try handle.close()
    case "disk-alias":
      try FileManager.default.linkItem(
        at: disk, to: fixture.root.appendingPathComponent("disk-alias"))
    case "disk-permissions":
      try FileManager.default.setAttributes([.posixPermissions: 0o660], ofItemAtPath: disk.path)
    default:
      sentinel = directory.appendingPathComponent(QemuPlatformIdentityCodec.variablesFilename)
    }
    let preserved = Data("preserved existing entry; not an identity".utf8)
    if let sentinel { try preserved.write(to: sentinel) }
    let before = try QemuFileIdentity(disk)
    let names = try FileManager.default.contentsOfDirectory(atPath: directory.path).sorted()
    let record = try QemuPlatformIdentityCodec.encode(
      for: fixture.configuration, resources: fixture.resources)
    #expect(throws: VMError.self) {
      try QemuCreationIdentityIO.create(
        configuration: fixture.configuration, in: directory, variables: Data(), record: record)
    }
    #expect(try QemuFileIdentity(disk) == before)
    #expect(try FileManager.default.contentsOfDirectory(atPath: directory.path).sorted() == names)
    if let sentinel { #expect(try Data(contentsOf: sentinel) == preserved) }
    #expect(
      !FileManager.default.fileExists(
        atPath: directory.appendingPathComponent(QemuPlatformIdentityCodec.filename).path))
    #expect(
      !FileManager.default.fileExists(
        atPath: directory.appendingPathComponent(QemuPlatformIdentityCodec.tpmDirectory).path))
    withExtendedLifetime(lock) {}
  }

  @Test(
    .enabled(
      if: FileManager.default.fileExists(atPath: qemuSecureBootSeedURL.path),
      "The optional local Windows runtime supplies the Secure Boot seed.")
  )
  func stoppedWindowsVMEnrollsSecureBootPreservingExistingVariablesAndEnforcingSafety()
    async throws
  {
    let seedBytes = try Data(contentsOf: qemuSecureBootSeedURL)
    #expect(QemuWindowsSecureBoot.matchesSeed(seedBytes))

    let fixture = try QemuCreationFixture()
    defer { fixture.close() }
    let bundledNoSB = try ReviewedQemuCreationResources(
      resources: fixture.resources.resources, uefiVariablesTemplate: Data(),
      legacyBundleIdentity: fixture.resources.resources, requiredHostMajorVersion: 26)
    let bundledWithSB = try ReviewedQemuCreationResources(
      resources: fixture.resources.resources, uefiVariablesTemplate: seedBytes,
      legacyBundleIdentity: fixture.resources.resources, requiredHostMajorVersion: 26)

    func makeStoppedVM(
      name: String, legacySchema1: Bool, initialVars: Data
    ) async throws -> URL {
      let vm = fixture.root.appendingPathComponent(name)
      let files = VMFiles()
      try await files.createDirectory(vm)
      let lock = try VMLock(directory: vm, expectedVMID: fixture.configuration.id)
      try await files.createSparseDisk(
        at: vm.appendingPathComponent(fixture.configuration.diskFile),
        bytes: fixture.configuration.diskBytes)
      let record = try QemuPlatformIdentityCodec.encode(
        for: fixture.configuration,
        resources: legacySchema1 ? fixture.resources : bundledNoSB)
      try QemuCreationIdentityIO.create(
        configuration: fixture.configuration, in: vm, variables: Data(), record: record)
      if !initialVars.isEmpty {
        let varsURL = vm.appendingPathComponent(QemuPlatformIdentityCodec.variablesFilename)
        try initialVars.write(to: varsURL)
        try FileManager.default.setAttributes(
          [.posixPermissions: 0o600], ofItemAtPath: varsURL.path)
      }
      try await files.atomicWrite(
        try ConfigurationCodec.encode(fixture.configuration),
        at: vm.appendingPathComponent("configuration.json"))
      withExtendedLifetime(lock) {}
      return vm
    }

    // 1. Legacy schema-v1 VM with existing BootOrder, Boot0000, authenticated custom var,
    //    and stale SecureBootEnable=00 / CustomMode=01 gets cleanly upgraded.
    let existingStore: [String: Any] = [
      "version": 2,
      "variables": [
        [
          "name": "BootOrder",
          "guid": "8be4df61-93ca-11d2-aa0d-00e098032b8c",
          "attr": 7,
          "data": "00000100",
        ],
        [
          "name": "Boot0000",
          "guid": "8be4df61-93ca-11d2-aa0d-00e098032b8c",
          "attr": 7,
          "data": "010000000800570069006e000000",
        ],
        [
          "name": "CustomAuth",
          "guid": "11111111-2222-3333-4444-555555555555",
          "attr": 0x27,
          "data": "abcdef01",
          "time": "ea070b1a0c0000000000000000000000",
          "digest": String(repeating: "aa", count: 32),
        ],
        [
          "name": "SecureBootEnable",
          "guid": "f0a30bc7-af08-4556-99c4-001009c93a44",
          "attr": 3,
          "data": "00",
        ],
        [
          "name": "CustomMode",
          "guid": "c076ec0c-7028-4399-a072-71ee5c448b9f",
          "attr": 3,
          "data": "01",
        ],
      ],
    ]
    let existingBytes = try JSONSerialization.data(withJSONObject: existingStore)
    let legacyVM = try await makeStoppedVM(
      name: "legacy-schema1-vm", legacySchema1: true, initialVars: existingBytes)

    #expect(
      QemuWindowsSecureBootEnrollment.inspect(
        configuration: fixture.configuration, in: legacyVM, resources: bundledNoSB)
        == .disabledRuntimeUnavailable)
    #expect(
      QemuWindowsSecureBootEnrollment.inspect(
        configuration: fixture.configuration, in: legacyVM, resources: bundledWithSB)
        == .disabledCanEnable)

    let enrolled = try await QemuWindowsSecureBootEnrollment.enable(
      configuration: fixture.configuration, in: legacyVM, resources: bundledWithSB)
    #expect(!enrolled.alreadyEnabled)
    #expect(enrolled.secureBootEnabled)
    #expect(enrolled.preservedVariableCount == 3)
    #expect(enrolled.totalVariableCount == 7)
    #expect(
      QemuWindowsSecureBootEnrollment.inspect(
        configuration: fixture.configuration, in: legacyVM, resources: bundledWithSB)
        == .enabled)

    // Verify BootOrder, Boot0000, CustomAuth (including time & digest) were preserved
    // and stale SecureBootEnable/CustomMode were cleared.
    let persistedVars = try Data(
      contentsOf: legacyVM.appendingPathComponent(QemuPlatformIdentityCodec.variablesFilename))
    try QemuWindowsSecureBoot.validateStore(persistedVars)
    let parsed = try #require(
      try JSONSerialization.jsonObject(with: persistedVars) as? [String: Any])
    let vars = try #require(parsed["variables"] as? [[String: Any]])
    let names = Set(vars.compactMap { $0["name"] as? String })
    #expect(names == ["BootOrder", "Boot0000", "CustomAuth", "PK", "KEK", "db", "dbx"])
    let custom = try #require(vars.first(where: { ($0["name"] as? String) == "CustomAuth" }))
    #expect(custom["time"] as? String == "ea070b1a0c0000000000000000000000")
    #expect(custom["digest"] as? String == String(repeating: "aa", count: 32))

    // Verify upgraded identity validates as Secure Boot enabled.
    let updatedIdentity = try Data(
      contentsOf: legacyVM.appendingPathComponent(QemuPlatformIdentityCodec.filename))
    #expect(
      try QemuPlatformIdentityCodec.validate(
        updatedIdentity, for: fixture.configuration, resources: bundledWithSB))

    // Idempotent second call succeeds without altering existing variables.
    let secondCall = try await QemuWindowsSecureBootEnrollment.enable(
      configuration: fixture.configuration, in: legacyVM, resources: bundledWithSB)
    #expect(secondCall.alreadyEnabled)
    #expect(secondCall.preservedVariableCount == 3)
    #expect(secondCall.totalVariableCount == 7)

    // 2. Empty uefi-vars.json schema-v2 VM upgrades cleanly.
    let emptyVM = try await makeStoppedVM(
      name: "empty-vars-vm", legacySchema1: false, initialVars: Data())
    let emptyResult = try await QemuWindowsSecureBootEnrollment.enable(
      configuration: fixture.configuration, in: emptyVM, resources: bundledWithSB)
    #expect(!emptyResult.alreadyEnabled && emptyResult.preservedVariableCount == 0)
    #expect(emptyResult.totalVariableCount == 4)

    // 3. Rejects concurrent writer lock, unsettled runtime-intent, pending disk growth, and bad perms.
    let busyVM = try await makeStoppedVM(
      name: "busy-vm", legacySchema1: false, initialVars: Data())
    do {
      let held = try VMLock(directory: busyVM, expectedVMID: fixture.configuration.id)
      await #expect(throws: VMError.self) {
        try await QemuWindowsSecureBootEnrollment.enable(
          configuration: fixture.configuration, in: busyVM, resources: bundledWithSB)
      }
      withExtendedLifetime(held) {}
    }

    let unsettledVM = try await makeStoppedVM(
      name: "unsettled-vm", legacySchema1: false, initialVars: Data())
    do {
      let lock = try VMLock(directory: unsettledVM, expectedVMID: fixture.configuration.id)
      let permit = try await VMFiles().beginRuntimeSession(
        in: unsettledVM, forVMID: fixture.configuration.id, lock: lock)
      withExtendedLifetime(permit) {}
      withExtendedLifetime(lock) {}
    }
    await #expect(throws: VMError.self) {
      try await QemuWindowsSecureBootEnrollment.enable(
        configuration: fixture.configuration, in: unsettledVM, resources: bundledWithSB)
    }

    let growthVM = try await makeStoppedVM(
      name: "growth-vm", legacySchema1: false, initialVars: Data())
    let files = VMFiles()
    var expandedConfiguration = fixture.configuration
    expandedConfiguration.diskBytes += 10 << 30
    let expandedBytes = try ConfigurationCodec.encode(expandedConfiguration)
    let journal = growthVM.appendingPathComponent(DiskGrowthIntent.filename)
    let identity = growthVM.appendingPathComponent(QemuPlatformIdentityCodec.filename)
    let identityBefore = try Data(contentsOf: identity)
    do {
      let lock = try VMLock(directory: growthVM, expectedVMID: fixture.configuration.id)
      let pending = try await files.beginDiskGrowth(
        in: growthVM, vmID: fixture.configuration.id, diskFile: fixture.configuration.diskFile,
        oldBytes: fixture.configuration.diskBytes, targetBytes: expandedConfiguration.diskBytes,
        originalConfiguration: ConfigurationCodec.encode(fixture.configuration),
        replacementConfiguration: expandedBytes, lock: lock)
      withExtendedLifetime(pending) {}
    }
    #expect(try await files.readDiskGrowthIntent(in: growthVM)?.state == .pending)
    await #expect(throws: VMError.self) {
      try await QemuWindowsSecureBootEnrollment.enable(
        configuration: fixture.configuration, in: growthVM, resources: bundledWithSB)
    }
    #expect(try Data(contentsOf: identity) == identityBefore)

    let completed = try await DiskGrowth().finish(in: growthVM, host: qemuCreationHost)
    #expect(completed.configuration == expandedConfiguration)
    let verifiedJournal = try Data(contentsOf: journal)
    let grownResult = try await QemuWindowsSecureBootEnrollment.enable(
      configuration: expandedConfiguration, in: growthVM, resources: bundledWithSB)
    #expect(grownResult.secureBootEnabled)
    #expect(try Data(contentsOf: journal) == verifiedJournal)

    let malformedGrowthVM = try await makeStoppedVM(
      name: "malformed-growth-vm", legacySchema1: false, initialVars: Data())
    try await files.atomicWrite(
      Data("{}".utf8), at: malformedGrowthVM.appendingPathComponent(DiskGrowthIntent.filename))
    await #expect(throws: VMError.self) {
      try await QemuWindowsSecureBootEnrollment.enable(
        configuration: fixture.configuration, in: malformedGrowthVM, resources: bundledWithSB)
    }

    let badPermVM = try await makeStoppedVM(
      name: "bad-perm-vm", legacySchema1: false, initialVars: Data())
    try FileManager.default.setAttributes(
      [.posixPermissions: 0o644],
      ofItemAtPath: badPermVM.appendingPathComponent(QemuPlatformIdentityCodec.variablesFilename)
        .path)
    #expect(
      QemuWindowsSecureBootEnrollment.inspect(
        configuration: fixture.configuration, in: badPermVM, resources: bundledWithSB)
        == .needsReview)
    await #expect(throws: VMError.self) {
      try await QemuWindowsSecureBootEnrollment.enable(
        configuration: fixture.configuration, in: badPermVM, resources: bundledWithSB)
    }
  }
}
