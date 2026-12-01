// SPDX-License-Identifier: Apache-2.0
import Foundation
import Testing

@testable import MacOpenVMApp

struct WindowsDisplayConsoleTests {
  @Test func selectionUsesOnlyTheTwoExistingQemuConsoles() {
    #expect(WindowsDisplayConsole.allCases.count == 2)
    #expect(WindowsDisplayConsole.firmware.chord == [0xffe3, 0xffe9, 0x31])
    #expect(WindowsDisplayConsole.gpu.chord == [0xffe3, 0xffe9, 0x32])
  }

  @Test func acceleratedSetupStartsOnTheConsoleWithTheInstaller() async throws {
    let media = try ISOFixture.write(
      ISOFixture.image(
        label: "CCCOMA_A64FRE_EN-US_DV9", bootCatalogVendor: "Microsoft Corporation"),
      filename: "transfer.iso")
    defer { try? FileManager.default.removeItem(at: media.deletingLastPathComponent()) }
    #expect(
      await WindowsDisplayConsole.forStartup(
        installationMedia: media.path, privateDisplayEvaluation: false) == .firmware)
    #expect(
      await WindowsDisplayConsole.forStartup(
        installationMedia: media.path, privateDisplayEvaluation: true) == .gpu)
  }

  @Test func transferDiscKeepsTheInstalledWindowsDisplay() async throws {
    let media = try ISOFixture.write(
      ISOFixture.image(label: "TRANSFER"), filename: "windows-arm64.iso")
    defer { try? FileManager.default.removeItem(at: media.deletingLastPathComponent()) }
    #expect(
      await WindowsDisplayConsole.forStartup(
        installationMedia: media.path, privateDisplayEvaluation: false) == .gpu)
    #expect(
      await WindowsDisplayConsole.forStartup(
        installationMedia: nil, privateDisplayEvaluation: false) == .gpu)
  }

  @Test func customBootCatalogKeepsTheFirmwareDisplayAvailable() async throws {
    let media = try ISOFixture.write(
      ISOFixture.image(label: "RECOVERY", bootCatalogVendor: "Recovery"))
    defer { try? FileManager.default.removeItem(at: media.deletingLastPathComponent()) }
    #expect(try InstallationISO.inspect(media) == .unidentified)
    #expect(
      await WindowsDisplayConsole.forStartup(
        installationMedia: media.path, privateDisplayEvaluation: false) == .firmware)
  }
}
