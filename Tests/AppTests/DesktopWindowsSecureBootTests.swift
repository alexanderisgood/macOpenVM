// SPDX-License-Identifier: Apache-2.0
import AppKit
import BackendAPI
import Foundation
import Qemu
import Testing
import VMCore
import VMStorage

@testable import MacOpenVMApp

@MainActor private final class SecureBootTestWindow: NSWindow {
  override func makeKeyAndOrderFront(_ sender: Any?) {}
}

@MainActor private final class ControlledSecureBootManager: DesktopWindowsSecureBootManaging {
  var status: QemuWindowsSecureBootStatus = .disabledCanEnable
  var inspectCalls = 0
  var enableCalls = 0
  var preservedCount = 4

  func inspect(configuration: VMConfiguration, in directory: URL) async
    -> QemuWindowsSecureBootStatus
  {
    inspectCalls += 1
    return status
  }

  func enable(configuration: VMConfiguration, in directory: URL) async throws
    -> QemuWindowsSecureBootEnrollmentResult
  {
    enableCalls += 1
    let already = status == .enabled
    status = .enabled
    return QemuWindowsSecureBootEnrollmentResult(
      vmID: configuration.id, alreadyEnabled: already,
      preservedVariableCount: preservedCount, totalVariableCount: preservedCount + 4,
      secureBootEnabled: true)
  }
}

@MainActor private final class StubWindowsReadiness: DesktopWindowsReadinessInspecting {
  func inspect(_ request: WindowsLaunchReadinessRequest) async -> DesktopWindowsReadinessInspection
  {
    .unavailable(.bundledWorkerUnavailable)
  }
}

@MainActor @Suite(.serialized) struct DesktopWindowsSecureBootTests {
  @Test func stoppedWindowsSessionInspectsAndEnablesSecureBootCleanly() async throws {
    let root = FileManager.default.temporaryDirectory.resolvingSymlinksInPath()
      .appendingPathComponent("sb-session-\(UUID().uuidString)")
    try FileManager.default.createDirectory(
      at: root, withIntermediateDirectories: false, attributes: [.posixPermissions: 0o700])
    defer { try? FileManager.default.removeItem(at: root) }

    let config = VMConfiguration(
      name: "Windows SB Test", guest: .windows11, backend: .qemuHVF,
      cpuCount: 2, memoryBytes: 4 << 30, diskBytes: 64 << 30)
    let files = VMFiles()
    try await files.atomicWrite(
      try ConfigurationCodec.encode(config),
      at: root.appendingPathComponent("configuration.json"))

    let manager = ControlledSecureBootManager()
    let session = DesktopSession(
      windowsReadinessInspection: StubWindowsReadiness(),
      windowsSecureBoot: manager)
    let owner = SecureBootTestWindow(
      contentRect: NSRect(x: 0, y: 0, width: 640, height: 480),
      styleMask: [.titled], backing: .buffered, defer: false)
    owner.isReleasedWhenClosed = false
    session.window = owner
    try await session.qualificationSelectVM(
      at: root.appendingPathComponent("configuration.json"), expectedID: config.id)

    let deadline = ContinuousClock.now + .seconds(2)
    while session.windowsSecureBootStatus == nil && ContinuousClock.now < deadline {
      try await Task.sleep(for: .milliseconds(10))
    }
    #expect(session.windowsSecureBootStatus == .disabledCanEnable)
    #expect(session.canEnableWindowsSecureBoot)
    #expect(session.windowsSecureBootSummary.contains("Off"))

    session.enableWindowsSecureBoot()
    let enableDeadline = ContinuousClock.now + .seconds(2)
    while (session.preparing || session.windowsSecureBootStatus != .enabled)
      && ContinuousClock.now < enableDeadline
    {
      try await Task.sleep(for: .milliseconds(10))
    }
    #expect(manager.enableCalls == 1)
    #expect(session.windowsSecureBootStatus == .enabled)
    #expect(!session.canEnableWindowsSecureBoot)
    #expect(session.windowsSecureBootSummary.contains("Enabled"))
    #expect(
      session.windowsSecureBootNotice?.contains("4 existing UEFI variables preserved") == true)
  }
}
