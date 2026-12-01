// SPDX-License-Identifier: LicenseRef-macOpenVM-Source-1.0
import BackendAPI
import CryptoKit
import Darwin
import Foundation

enum RegisteredQemuIO {
  struct CheckedFile {
    fileprivate let url: URL
    fileprivate let metadata: stat

    func requireUnchanged() throws {
      try RegisteredQemuIO.ancestry(
        url.deletingLastPathComponent(), homebrew: url.path.hasPrefix("/opt/homebrew/Cellar/"))
      var named = stat()
      guard lstat(url.path, &named) == 0, RegisteredQemuIO.stable(metadata, named)
      else { throw registeredQemuFailure() }
    }
  }

  static func ancestry(_ url: URL, homebrew: Bool = false) throws {
    guard QemuCreationLocalPath.isValid(url, maximumBytes: 4096) else {
      throw registeredQemuFailure()
    }
    var path = ""
    for component in url.path.split(separator: "/") {
      path += "/" + component
      var info = stat()
      guard lstat(path, &info) == 0, info.st_mode & S_IFMT == S_IFDIR,
        info.st_uid == 0 || info.st_uid == geteuid()
      else { throw registeredQemuFailure() }
      let reviewedCellar =
        homebrew && path == "/opt/homebrew/Cellar" && info.st_uid == geteuid()
        && info.st_gid == 80 && info.st_mode & 0o7777 == 0o775
      // macOS's system Applications directory is writable by the admin group.
      let systemApplications =
        path == "/Applications" && info.st_uid == 0 && info.st_gid == 80
        && info.st_mode & 0o002 == 0
      guard
        info.st_mode & 0o022 == 0 || path == "/private/tmp" || reviewedCellar || systemApplications
      else {
        throw registeredQemuFailure()
      }
    }
  }
  static func directory(_ url: URL) throws -> stat {
    try ancestry(url)
    var info = stat()
    guard lstat(url.path, &info) == 0, info.st_uid == geteuid(), info.st_mode & 0o7777 == 0o700
    else { throw registeredQemuFailure() }
    return info
  }
  /// Hash every verified byte and retain only the prefix the caller needs.
  static func reviewed(
    _ url: URL, count: UInt64, sha256: String, prefix: Int? = nil
  ) throws -> Data {
    try inspect(url, count: count, sha256: sha256, prefix: prefix).header
  }

  static func inspect(
    _ url: URL, count: UInt64, sha256: String, prefix: Int?, executable: Bool = false
  ) throws -> (header: Data, file: CheckedFile) {
    guard registeredDigestShape(sha256), count > 0, count <= 134_217_728 else {
      throw registeredQemuFailure()
    }
    let prefix = min(prefix ?? Int(count), Int(count))
    guard prefix >= 0 else { throw registeredQemuFailure() }
    var header = Data(capacity: prefix)
    var hash = SHA256()
    let metadata = try consume(
      url, maximum: Int(count), mode: nil, homebrew: url.path.hasPrefix("/opt/homebrew/Cellar/")
    ) { chunk in
      hash.update(data: chunk)
      if header.count < prefix {
        header.append(chunk.prefix(prefix - header.count))
      }
    }
    guard UInt64(metadata.st_size) == count, !executable || metadata.st_mode & 0o111 != 0,
      hash.finalize().map({ String(format: "%02x", $0) }).joined() == sha256
    else { throw registeredQemuFailure() }
    return (header, CheckedFile(url: url, metadata: metadata))
  }
  static func read(_ url: URL, maximum: Int, mode: mode_t?, homebrew: Bool = false) throws -> Data {
    var bytes = Data()
    _ = try consume(url, maximum: maximum, mode: mode, homebrew: homebrew) { bytes.append($0) }
    return bytes
  }
  private static func consume(
    _ url: URL, maximum: Int, mode: mode_t?, homebrew: Bool, accept: (Data) -> Void
  ) throws -> stat {
    guard QemuCreationLocalPath.isValid(url, maximumBytes: 4096) else {
      throw registeredQemuFailure()
    }
    try ancestry(url.deletingLastPathComponent(), homebrew: homebrew)
    let fd = open(url.path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
    guard fd >= 0 else { throw registeredQemuFailure() }
    defer { close(fd) }
    var before = stat()
    guard fstat(fd, &before) == 0, fileSafe(before, mode: mode),
      before.st_size >= 0, before.st_size <= maximum
    else { throw registeredQemuFailure() }
    let handle = FileHandle(fileDescriptor: fd, closeOnDealloc: false)
    var length = 0
    while let chunk = try handle.read(upToCount: min(1_048_576, maximum - length + 1)),
      !chunk.isEmpty
    {
      length += chunk.count
      guard length <= maximum else { throw registeredQemuFailure() }
      accept(chunk)
    }
    var after = stat()
    var named = stat()
    guard fstat(fd, &after) == 0, lstat(url.path, &named) == 0,
      stable(before, after), stable(after, named), length == after.st_size
    else { throw registeredQemuFailure() }
    return after
  }
  static func readOnlyImage(_ url: URL) throws {
    guard QemuCreationLocalPath.isValid(url, maximumBytes: 4096) else {
      throw registeredQemuFailure()
    }
    try ancestry(url.deletingLastPathComponent())
    let fd = open(url.path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
    guard fd >= 0 else { throw registeredQemuFailure() }
    defer { close(fd) }
    var opened = stat()
    var named = stat()
    guard fstat(fd, &opened) == 0, opened.st_mode & S_IFMT == S_IFREG,
      opened.st_size > 0, UInt64(opened.st_size) <= 16 * 1_073_741_824,
      opened.st_uid == geteuid() || opened.st_uid == 0, opened.st_mode & 0o022 == 0,
      lstat(url.path, &named) == 0, opened.st_dev == named.st_dev, opened.st_ino == named.st_ino,
      opened.st_size == named.st_size, opened.st_mode == named.st_mode
    else { throw registeredQemuFailure() }
  }
  static func writable(_ url: URL, bytes: UInt64? = nil, maximum: UInt64) throws {
    guard QemuCreationLocalPath.isValid(url, maximumBytes: 4096) else {
      throw registeredQemuFailure()
    }
    var info = stat()
    guard lstat(url.path, &info) == 0, fileSafe(info, mode: 0o600), info.st_uid == geteuid(),
      info.st_size >= 0,
      UInt64(info.st_size) <= maximum, bytes == nil || UInt64(info.st_size) == bytes
    else { throw registeredQemuFailure() }
  }
  static func platformState(
    in directory: URL, diskFile: String, diskBytes: UInt64, secureBootEnabled: Bool
  ) throws {
    _ = try self.directory(directory)
    try writable(directory.appendingPathComponent(diskFile), bytes: diskBytes, maximum: diskBytes)
    let variables = directory.appendingPathComponent(QemuPlatformIdentityCodec.variablesFilename)
    try writable(variables, maximum: 1_048_576)
    if secureBootEnabled {
      try QemuWindowsSecureBoot.validateStore(read(variables, maximum: 1_048_576, mode: 0o600))
    }
    let tpm = directory.appendingPathComponent(QemuPlatformIdentityCodec.tpmDirectory)
    _ = try self.directory(tpm)
    let names = Set(try FileManager.default.contentsOfDirectory(atPath: tpm.path))
    guard names.isEmpty || names == [".lock", "tpm2-00.permall"] else {
      throw registeredQemuFailure()
    }
    for name in names { try writable(tpm.appendingPathComponent(name), maximum: 16_777_216) }
  }
  private static func fileSafe(_ info: stat, mode: mode_t?) -> Bool {
    info.st_mode & S_IFMT == S_IFREG && info.st_nlink == 1
      && (info.st_uid == geteuid() || info.st_uid == 0)
      && info.st_mode & 0o022 == 0 && (mode == nil || info.st_mode & 0o7777 == mode)
  }
  private static func stable(_ a: stat, _ b: stat) -> Bool {
    fileSafe(b, mode: nil) && a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_mode == b.st_mode
      && a.st_uid == b.st_uid && a.st_gid == b.st_gid && a.st_nlink == b.st_nlink
      && a.st_size == b.st_size
      && a.st_mtimespec.tv_sec == b.st_mtimespec.tv_sec
      && a.st_mtimespec.tv_nsec == b.st_mtimespec.tv_nsec
      && a.st_ctimespec.tv_sec == b.st_ctimespec.tv_sec
      && a.st_ctimespec.tv_nsec == b.st_ctimespec.tv_nsec
  }
}
