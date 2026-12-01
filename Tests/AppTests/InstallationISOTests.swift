// SPDX-License-Identifier: Apache-2.0
import BackendAPI
import Foundation
import Testing

@testable import MacOpenVMApp

struct InstallationISOTests {
  @Test func detectsWindowsHybridFromContentDespiteFilename() throws {
    let image = try ISOFixture.write(
      ISOFixture.image(
        label: "CCCOMA_A64FRE_EN-US_DV9", bootCatalogVendor: "Microsoft Corporation"),
      filename: "linux-x86.iso")
    defer { try? FileManager.default.removeItem(at: image.deletingLastPathComponent()) }
    #expect(try InstallationISO.inspect(image) == .windows)
  }

  @Test func detectsLinuxByInstallerDirectoryAndARM64BootFile() throws {
    let image = try ISOFixture.write(ISOFixture.image(label: "INSTALLER", boot: "BOOTAA64.EFI"))
    defer { try? FileManager.default.removeItem(at: image.deletingLastPathComponent()) }
    #expect(try InstallationISO.inspect(image) == .linux)
  }

  @Test func refusesIntelMediaAndDistinguishesUnknownFromInvalid() throws {
    let image = try ISOFixture.write(ISOFixture.image(label: "Custom ISO", boot: "BOOTX64.EFI"))
    defer { try? FileManager.default.removeItem(at: image.deletingLastPathComponent()) }
    #expect(throws: VMError.self) { try InstallationISO.inspect(image) }
    try ISOFixture.image(label: "TRANSFER").write(to: image)
    #expect(try InstallationISO.inspect(image) == .unidentified)
    try Data("Ubuntu ARM64".utf8).write(to: image)
    #expect(throws: VMError.self) { try InstallationISO.inspect(image) }
  }
}

enum ISOFixture {
  static func write(_ data: Data, filename: String = "install.iso") throws -> URL {
    let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: false)
    let image = directory.appendingPathComponent(filename)
    try data.write(to: image)
    return image
  }

  static func image(label: String, boot: String? = nil, bootCatalogVendor: String? = nil) -> Data {
    var image = Data(count: 27 * 2048)
    func write(_ bytes: [UInt8], at offset: Int) {
      image.replaceSubrange(offset..<(offset + bytes.count), with: bytes)
    }
    func ascii(_ text: String, at offset: Int) { write(Array(text.utf8), at: offset) }
    func record(_ name: [UInt8], sector: UInt8, directory: Bool, at offset: Int) -> Int {
      let length = 33 + name.count + (name.count.isMultiple(of: 2) ? 1 : 0)
      image[offset] = UInt8(length)
      image[offset + 2] = sector
      image[offset + 11] = 8
      image[offset + 25] = directory ? 2 : 0
      image[offset + 32] = UInt8(name.count)
      write(name, at: offset + 33)
      return length
    }
    let primary = 16 * 2048
    image[primary] = 1
    ascii("CD001", at: primary + 1)
    image[primary + 6] = 1
    ascii(label, at: primary + 40)
    _ = record([0], sector: 20, directory: true, at: primary + 156)
    if let bootCatalogVendor {
      let bootRecord = 17 * 2048
      ascii("CD001", at: bootRecord + 1)
      image[bootRecord + 6] = 1
      ascii("EL TORITO SPECIFICATION", at: bootRecord + 7)
      image[bootRecord + 71] = 23
      image[23 * 2048] = 1
      ascii(bootCatalogVendor, at: 23 * 2048 + 4)
      write([0x55, 0xAA], at: 23 * 2048 + 30)
    }
    if let boot {
      let root = 20 * 2048
      let next = record(Array("EFI".utf8), sector: 21, directory: true, at: root)
      _ = record(Array("CASPER".utf8), sector: 24, directory: true, at: root + next)
      _ = record(Array("BOOT".utf8), sector: 22, directory: true, at: 21 * 2048)
      _ = record(Array("\(boot);1".utf8), sector: 25, directory: false, at: 22 * 2048)
    }
    return image
  }
}
