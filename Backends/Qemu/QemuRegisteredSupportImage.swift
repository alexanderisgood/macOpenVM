// SPDX-License-Identifier: LicenseRef-macOpenVM-Source-1.0
import Foundation

/// Independent caller/code-reviewed public data image, never decoded from a VM
/// path or minted by hashing a user selection. This is not driver-health,
/// executable-signature, enrollment, autorun or released setup-tool authority.
public struct ReviewedQemuSupportImage: Equatable, Sendable {
  public let url: URL
  public let byteCount: UInt64
  public let sha256: String
  let selectionPath: String

  public init(url: URL, byteCount: UInt64, sha256: String) throws {
    try self.init(url: url, byteCount: byteCount, sha256: sha256, selectionPath: url.path)
  }

  private init(url: URL, byteCount: UInt64, sha256: String, selectionPath: String) throws {
    guard QemuCreationLocalPath.isValid(url, maximumBytes: 4096),
      (512...134_217_728).contains(byteCount), byteCount % 512 == 0,
      registeredDigestShape(sha256)
    else { throw registeredQemuFailure() }
    self.url = url
    self.byteCount = byteCount
    self.sha256 = sha256
    self.selectionPath = selectionPath
  }

  /// A saved reference to this exact tools profile in a previous app location.
  /// The only readable bytes remain the independently reviewed bundled image.
  func acceptingPreviousBundlePath(_ path: String) throws -> Self {
    let previous = URL(fileURLWithPath: path)
    let tools = previous.deletingLastPathComponent()
    let resources = tools.deletingLastPathComponent()
    let contents = resources.deletingLastPathComponent()
    guard path == previous.path, path.hasPrefix("/"),
      QemuCreationLocalPath.isValid(previous, maximumBytes: 4096),
      previous.lastPathComponent == url.lastPathComponent, tools.lastPathComponent == "GuestTools",
      resources.lastPathComponent == "Resources", contents.lastPathComponent == "Contents",
      contents.deletingLastPathComponent().pathExtension == "app"
    else { throw registeredQemuFailure() }
    return try Self(url: url, byteCount: byteCount, sha256: sha256, selectionPath: path)
  }
  public func verify() throws {
    // The existing pinned reader checks no-follow ancestry/regular type,
    // owner/link/write modes, exact length/hash and stable named/FD identity.
    _ = try RegisteredQemuIO.reviewed(url, count: byteCount, sha256: sha256, prefix: 0)
  }
}
