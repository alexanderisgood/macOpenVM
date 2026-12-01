// SPDX-License-Identifier: LicenseRef-macOpenVM-Source-1.0
import AppKit
import BackendAPI
import Foundation
import Qemu
import VMCore

@MainActor protocol DesktopWindowsSecureBootManaging {
  func inspect(configuration: VMConfiguration, in directory: URL) async
    -> QemuWindowsSecureBootStatus
  func enable(configuration: VMConfiguration, in directory: URL) async throws
    -> QemuWindowsSecureBootEnrollmentResult
}

struct NativeDesktopWindowsSecureBootManager: DesktopWindowsSecureBootManaging {
  func inspect(configuration: VMConfiguration, in directory: URL) async
    -> QemuWindowsSecureBootStatus
  {
    await Task.detached(priority: .utility) {
      let project = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
        .deletingLastPathComponent()
      guard
        let resources = try? QemuRegisteredCatalog.secureBootCreationResources(
          projectRoot: project)
      else { return .needsReview }
      return QemuWindowsSecureBootEnrollment.inspect(
        configuration: configuration, in: directory, resources: resources)
    }.value
  }

  func enable(configuration: VMConfiguration, in directory: URL) async throws
    -> QemuWindowsSecureBootEnrollmentResult
  {
    try await Task.detached(priority: .utility) {
      let project = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
        .deletingLastPathComponent()
      let resources = try QemuRegisteredCatalog.secureBootCreationResources(projectRoot: project)
      return try await QemuWindowsSecureBootEnrollment.enable(
        configuration: configuration, in: directory, resources: resources)
    }.value
  }
}

enum WindowsSecureBootCopy {
  static func summary(for status: QemuWindowsSecureBootStatus?) -> String {
    switch status {
    case .none: "Checking…"
    case .enabled: "Enabled · Microsoft ARM64 defaults"
    case .disabledCanEnable: "Off · Microsoft ARM64 defaults ready to enroll"
    case .disabledRuntimeUnavailable: "Off · Bundled runtime required to enable"
    case .needsReview: "Needs review · Inspect VM files before changing"
    }
  }

  static let confirmationTitle = "Enable UEFI Secure Boot for this Windows VM?"

  static let confirmationMessage =
    "macOpenVM will enroll Microsoft ARM64 UEFI Secure Boot defaults (PK, KEK, db, dbx) into this stopped VM’s variable store and enforce Secure Boot on future starts.\n\nExisting Windows boot entries and UEFI variables are preserved. Unsigned or test-signed kernel drivers will not load while Secure Boot is enforced."
}
