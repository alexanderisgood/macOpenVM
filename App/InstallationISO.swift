// SPDX-License-Identifier: LicenseRef-macOpenVM-Source-1.0
import BackendAPI
import Darwin
import Foundation

/// Read a small amount of installation metadata without mounting or running the image.
enum InstallationISO: Equatable, Sendable {
  case windows, linux, unidentified

  static func inspect(_ url: URL) throws -> Self {
    try inspectMedia(url).kind
  }

  static func prefersFirmwareDisplay(_ url: URL) throws -> Bool {
    let media = try inspectMedia(url)
    return media.kind == .windows || media.hasBootCatalog
  }

  private static func inspectMedia(_ url: URL) throws -> (kind: Self, hasBootCatalog: Bool) {
    let descriptor = open(url.path, O_RDONLY | O_NONBLOCK | O_CLOEXEC)
    guard descriptor >= 0 else {
      throw VMError(
        .storage, "The installation image could not be opened.",
        recovery: "Choose a readable local ISO file.")
    }
    let file = FileHandle(fileDescriptor: descriptor, closeOnDealloc: true)
    defer { try? file.close() }
    var statBuffer = stat()
    guard fstat(descriptor, &statBuffer) == 0, statBuffer.st_mode & S_IFMT == S_IFREG else {
      throw invalidImage
    }

    var primary: Data?
    var bootCatalog: UInt64?
    var hasUDF = false
    for sector in 16..<48 {
      let block = try read(file, at: UInt64(sector) * sectorSize, count: Int(sectorSize))
      guard block.count == sectorSize else { break }
      let identifier = ascii(block[1..<6])
      if identifier == "NSR02" || identifier == "NSR03" { hasUDF = true }
      guard identifier == "CD001", block[6] == 1 else { continue }
      if block[0] == 0, ascii(block[7..<39]).hasPrefix("EL TORITO SPECIFICATION") {
        bootCatalog = littleEndian(block, at: 71)
      } else if block[0] == 1, primary == nil {
        primary = block
      }
    }
    let catalog = try bootCatalog.map { try read(file, at: $0 * sectorSize, count: 32) }
    let hasBootCatalog =
      catalog.map { $0.count == 32 && $0[0] == 1 && $0[30] == 0x55 && $0[31] == 0xAA } ?? false
    guard let primary else {
      if hasUDF { return (.unidentified, hasBootCatalog) }
      throw invalidImage
    }
    let label = ascii(primary[40..<72]).uppercased()
    let rootExtent = extent(primary, at: 156)
    guard rootExtent.isDirectory, rootExtent.size > 0,
      rootExtent.sector * sectorSize + rootExtent.size <= UInt64(statBuffer.st_size)
    else { throw invalidImage }
    let root = try directory(file, extent: rootExtent)
    let efi = try directory(file, extent: root["EFI"])
    let boot = try directory(file, extent: efi["BOOT"])
    let sources = try directory(file, extent: root["SOURCES"])

    // Microsoft ISO/UDF hybrids can expose only a README in the ISO directory.
    // The El Torito validation entry and architecture-coded Microsoft volume label
    // identify that layout without parsing UDF allocation descriptors.
    let microsoftCatalog =
      hasBootCatalog
      && (catalog.map { ascii($0[4..<28]).uppercased().contains("MICROSOFT") } ?? false)
    let tokens = Set(label.split(whereSeparator: { !$0.isLetter && !$0.isNumber }).map(String.init))
    let armLabel = !tokens.isDisjoint(with: ["ARM64", "AARCH64", "A64FRE", "A64CHK"])
    let intelLabel =
      !tokens.isDisjoint(with: ["AMD64", "X86", "X64", "X64FRE", "X86FRE", "X86CHK", "X64CHK"])
      || label.contains("X86_64")
    let armBoot = boot["BOOTAA64.EFI"] != nil
    let intelBoot = boot["BOOTX64.EFI"] != nil || boot["BOOTIA32.EFI"] != nil
    let windows = (root["SETUP.EXE"] != nil && sources["BOOT.WIM"] != nil) || microsoftCatalog
    let linux =
      [
        "UBUNTU", "DEBIAN", "FEDORA", "ALPINE", "ARCHLINUX", "OPENSUSE", "ROCKY", "ALMALINUX",
        "RHEL", "CENTOS", "NIXOS", "KALI", "LINUX",
      ]
      .contains(where: label.contains)
      || ["CASPER", "LIVEOS", "ISOLINUX", "APKS", "DISTS"].contains { root[$0] != nil }

    if !armBoot && intelBoot && armLabel { return (.unidentified, hasBootCatalog) }
    if !armBoot && !armLabel && (intelBoot || (intelLabel && (windows || linux))) {
      throw VMError(
        .unsupported, "This ISO targets Intel or AMD processors.",
        recovery: "Choose an ARM64 (AArch64) installation ISO for this Mac.")
    }
    guard armBoot || armLabel else { return (.unidentified, hasBootCatalog) }
    if windows && !linux { return (.windows, hasBootCatalog) }
    if linux && !windows { return (.linux, hasBootCatalog) }
    return (.unidentified, hasBootCatalog)
  }

  private static let sectorSize: UInt64 = 2048
  private static let invalidImage = VMError(
    .invalidConfiguration,
    "This file could not be read as an installation ISO.",
    recovery: "Choose a Windows or Linux installation ISO.")

  private struct Extent {
    let sector: UInt64
    let size: UInt64
    let isDirectory: Bool
  }

  private static func extent(_ record: Data, at offset: Int) -> Extent {
    Extent(
      sector: littleEndian(record, at: offset + 2), size: littleEndian(record, at: offset + 10),
      isDirectory: record[offset + 25] & 2 != 0)
  }

  private static func directory(_ file: FileHandle, extent: Extent?) throws -> [String: Extent] {
    guard let extent, extent.isDirectory, extent.size > 0, extent.size <= 1_048_576 else {
      return [:]
    }
    let data = try read(file, at: extent.sector * sectorSize, count: Int(extent.size))
    var entries: [String: Extent] = [:]
    var index = 0
    while index < data.count {
      let length = Int(data[index])
      if length == 0 {
        index = (index / Int(sectorSize) + 1) * Int(sectorSize)
        continue
      }
      guard length >= 34, index + length <= data.count else { break }
      let nameLength = Int(data[index + 32])
      if nameLength > 0, 33 + nameLength <= length {
        let name =
          ascii(data[(index + 33)..<(index + 33 + nameLength)])
          .split(separator: ";", maxSplits: 1).first.map(String.init) ?? ""
        entries[name.uppercased().trimmingCharacters(in: CharacterSet(charactersIn: "."))] =
          Self.extent(data, at: index)
      }
      index += length
    }
    return entries
  }

  private static func read(_ file: FileHandle, at offset: UInt64, count: Int) throws -> Data {
    try file.seek(toOffset: offset)
    return try file.read(upToCount: count) ?? Data()
  }

  private static func ascii(_ data: Data) -> String { String(decoding: data, as: UTF8.self) }

  private static func littleEndian(_ data: Data, at offset: Int) -> UInt64 {
    (0..<4).reduce(0) { $0 | UInt64(data[offset + $1]) << ($1 * 8) }
  }
}
