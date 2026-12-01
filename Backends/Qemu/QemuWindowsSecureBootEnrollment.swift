// SPDX-License-Identifier: LicenseRef-macOpenVM-Source-1.0
import BackendAPI
import Darwin
import Foundation
import VMStorage

/// Point-in-time Secure Boot state for a saved Windows 11 ARM64 QEMU VM.
/// Read-only inspection confers no writer lease or runtime authority.
public enum QemuWindowsSecureBootStatus: String, Equatable, Sendable, Codable {
  case enabled
  case disabledCanEnable
  case disabledRuntimeUnavailable
  case needsReview
}

/// Confirmed result of enrolling Microsoft ARM64 UEFI Secure Boot defaults
/// into a stopped Windows 11 ARM64 VM while preserving non-Secure-Boot variables.
public struct QemuWindowsSecureBootEnrollmentResult: Equatable, Sendable, Encodable {
  public let vmID: UUID
  public let alreadyEnabled: Bool
  public let preservedVariableCount: Int
  public let totalVariableCount: Int
  public let secureBootEnabled: Bool

  public init(
    vmID: UUID, alreadyEnabled: Bool, preservedVariableCount: Int, totalVariableCount: Int,
    secureBootEnabled: Bool
  ) {
    self.vmID = vmID
    self.alreadyEnabled = alreadyEnabled
    self.preservedVariableCount = preservedVariableCount
    self.totalVariableCount = totalVariableCount
    self.secureBootEnabled = secureBootEnabled
  }
}

/// Inspects and upgrades stopped Windows 11 ARM64 VMs to enforce UEFI Secure Boot
/// using the pinned Microsoft ARM64 v1.7.2 LegacyFirmwareDefaults database.
public enum QemuWindowsSecureBootEnrollment {
  /// Read-only point-in-time inspection of Secure Boot state on disk.
  public static func inspect(
    configuration: VMConfiguration, in directory: URL, resources: ReviewedQemuCreationResources
  ) -> QemuWindowsSecureBootStatus {
    guard isWindowsQemuConfiguration(configuration) else { return .needsReview }
    do {
      _ = try RegisteredQemuIO.directory(directory)
      let identity = try RegisteredQemuIO.read(
        directory.appendingPathComponent(QemuPlatformIdentityCodec.filename),
        maximum: QemuPlatformIdentityCodec.maximumBytes, mode: 0o600)
      let enabled = try QemuPlatformIdentityCodec.validate(
        identity, for: configuration, resources: resources)
      let variables = try RegisteredQemuIO.read(
        directory.appendingPathComponent(QemuPlatformIdentityCodec.variablesFilename),
        maximum: 1_048_576, mode: 0o600)
      if enabled {
        _ = try QemuWindowsSecureBoot.validateStore(variables)
        return .enabled
      }
      _ = try QemuWindowsSecureBoot.countVariables(variables)
      return resources.secureBootEnabled ? .disabledCanEnable : .disabledRuntimeUnavailable
    } catch {
      return .needsReview
    }
  }

  /// Acquires the VM's exclusive writer lock, verifies the VM is stopped and settled,
  /// merges the pinned Microsoft ARM64 Secure Boot databases into `uefi-vars.json`
  /// while preserving existing boot entries and UEFI variables, and atomically
  /// updates `qemu-platform.json` to enable `force-secure-boot=on` on next launch.
  public static func enable(
    configuration: VMConfiguration, in directory: URL, resources: ReviewedQemuCreationResources
  ) async throws -> QemuWindowsSecureBootEnrollmentResult {
    guard isWindowsQemuConfiguration(configuration),
      resources.secureBootEnabled,
      QemuWindowsSecureBoot.matchesSeed(resources.uefiVariablesTemplate)
    else {
      throw secureBootFailure(
        .unsupported,
        "Verified Microsoft ARM64 Secure Boot defaults are unavailable in this runtime.")
    }

    let expectedParent = try RegisteredQemuIO.directory(directory)
    // Writer admission verifies the disk and sidecars of any completed expansion.
    let lock = try VMLock(directory: directory, expectedVMID: configuration.id)
    defer { withExtendedLifetime(lock) {} }
    guard lock.owns(directory) else {
      throw secureBootFailure(
        .busy, "Another session holds this VM. Shut it down before enabling Secure Boot.")
    }

    let configBytes = try RegisteredQemuIO.read(
      directory.appendingPathComponent("configuration.json"), maximum: 16_384, mode: 0o600)
    let current = try JSONDecoder().decode(VMConfiguration.self, from: configBytes)
    guard current == configuration else {
      throw secureBootFailure(
        .staleOperation,
        "The saved VM configuration changed before Secure Boot could be enabled.")
    }

    if let intent = try await VMFiles().readRuntimeIntent(in: directory) {
      guard intent.state == .settled, intent.vmID == configuration.id else {
        throw secureBootFailure(
          .busy,
          "This VM has an unsettled runtime record. Resolve or recover it before enabling Secure Boot."
        )
      }
    }

    let identityURL = directory.appendingPathComponent(QemuPlatformIdentityCodec.filename)
    let identityBytes = try RegisteredQemuIO.read(
      identityURL, maximum: QemuPlatformIdentityCodec.maximumBytes, mode: 0o600)
    let alreadyEnabled = try QemuPlatformIdentityCodec.validate(
      identityBytes, for: configuration, resources: resources)

    try RegisteredQemuIO.platformState(
      in: directory, diskFile: configuration.diskFile, diskBytes: configuration.diskBytes,
      secureBootEnabled: alreadyEnabled)

    let variablesURL = directory.appendingPathComponent(
      QemuPlatformIdentityCodec.variablesFilename)
    let existingVars = try RegisteredQemuIO.read(variablesURL, maximum: 1_048_576, mode: 0o600)

    if alreadyEnabled {
      let counts = try QemuWindowsSecureBoot.countVariables(existingVars)
      return QemuWindowsSecureBootEnrollmentResult(
        vmID: configuration.id, alreadyEnabled: true,
        preservedVariableCount: counts.nonSecureBoot, totalVariableCount: counts.total,
        secureBootEnabled: true)
    }

    let merged = try QemuWindowsSecureBoot.mergeSeed(
      resources.uefiVariablesTemplate, into: existingVars)
    let updatedIdentity = try QemuPlatformIdentityCodec.encode(
      for: configuration, resources: resources)
    guard
      try QemuPlatformIdentityCodec.validate(
        updatedIdentity, for: configuration, resources: resources)
    else { throw registeredQemuFailure() }

    let anchor = open(
      directory.path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
    guard anchor >= 0 else { throw registeredQemuFailure() }
    defer { close(anchor) }
    try verifyAnchor(anchor, directory: directory, expected: expectedParent, lock: lock)

    // Crash-safe ordering: persist enrolled uefi-vars.json BEFORE flipping
    // qemu-platform.json to Secure Boot enabled so a power loss mid-upgrade
    // never leaves qemu-platform.json claiming Secure Boot without keys.
    try atomicReplace(
      merged.data, name: QemuPlatformIdentityCodec.variablesFilename, at: anchor)
    try atomicReplace(
      updatedIdentity, name: QemuPlatformIdentityCodec.filename, at: anchor)
    guard fsync(anchor) == 0 else { throw registeredQemuFailure() }

    try verifyAnchor(anchor, directory: directory, expected: expectedParent, lock: lock)
    try RegisteredQemuIO.platformState(
      in: directory, diskFile: configuration.diskFile, diskBytes: configuration.diskBytes,
      secureBootEnabled: true)
    let verifiedIdentity = try RegisteredQemuIO.read(
      identityURL, maximum: QemuPlatformIdentityCodec.maximumBytes, mode: 0o600)
    guard
      try QemuPlatformIdentityCodec.validate(
        verifiedIdentity, for: configuration, resources: resources)
    else { throw registeredQemuFailure() }

    return QemuWindowsSecureBootEnrollmentResult(
      vmID: configuration.id, alreadyEnabled: false,
      preservedVariableCount: merged.preservedCount, totalVariableCount: merged.totalCount,
      secureBootEnabled: true)
  }

  private static func isWindowsQemuConfiguration(_ configuration: VMConfiguration) -> Bool {
    configuration.guest == .windows11 && configuration.backend == .qemuHVF
      && configuration.architecture == .arm64 && configuration.boot == .efi
  }

  private static func verifyAnchor(
    _ anchor: Int32, directory: URL, expected: stat, lock: VMLock
  ) throws {
    var opened = stat()
    var named = stat()
    guard lock.owns(directory), fstat(anchor, &opened) == 0, lstat(directory.path, &named) == 0,
      opened.st_mode & S_IFMT == S_IFDIR, opened.st_uid == geteuid(),
      opened.st_mode & 0o7777 == 0o700,
      opened.st_dev == expected.st_dev, opened.st_ino == expected.st_ino,
      opened.st_dev == named.st_dev, opened.st_ino == named.st_ino
    else { throw registeredQemuFailure() }
  }

  private static func atomicReplace(_ bytes: Data, name: String, at anchor: Int32) throws {
    let tempName = ".\(name).sb-\(UUID().uuidString).tmp"
    let fd = openat(
      anchor, tempName, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0o600)
    guard fd >= 0 else { throw registeredQemuFailure() }
    var linked = true
    defer {
      if linked { _ = unlinkat(anchor, tempName, 0) }
    }
    do {
      defer { close(fd) }
      guard fchmod(fd, 0o600) == 0 else { throw registeredQemuFailure() }
      try bytes.withUnsafeBytes { buffer in
        var offset = 0
        while offset < buffer.count {
          let written = Darwin.write(
            fd, buffer.baseAddress?.advanced(by: offset), buffer.count - offset)
          if written < 0 && errno == EINTR { continue }
          guard written > 0 else { throw registeredQemuFailure() }
          offset += written
        }
      }
      var info = stat()
      guard fstat(fd, &info) == 0, info.st_mode & S_IFMT == S_IFREG, info.st_uid == geteuid(),
        info.st_nlink == 1, info.st_mode & 0o7777 == 0o600, info.st_size == bytes.count,
        fsync(fd) == 0
      else { throw registeredQemuFailure() }
    }
    guard renameat(anchor, tempName, anchor, name) == 0 else { throw registeredQemuFailure() }
    linked = false
  }

  private static func secureBootFailure(_ code: VMError.Code, _ message: String) -> VMError {
    VMError(
      code, message,
      recovery: "Preserve the VM folder and inspect its status before trying again.")
  }
}
