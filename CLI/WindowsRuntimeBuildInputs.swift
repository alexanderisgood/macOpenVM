// SPDX-License-Identifier: LicenseRef-macOpenVM-Source-1.0
import BackendAPI
import Foundation
import Qemu

/// Export only from the code-reviewed catalogue. VM configuration and guest media
/// are never inputs to the packaging tool.
struct WindowsRuntimeBuildInputs: Encodable {
  struct File: Encodable {
    let name: String
    let source: String
    let byteCount: UInt64
    let sha256: String
    let kind: Kind
    let imports: [String]
    let aliases: [String]

    enum Kind: String, Encodable {
      case qemu, executable, library, data
    }

    init(
      name: String, source: URL, byteCount: UInt64, sha256: String, kind: Kind,
      imports: [String] = [], aliases: [String] = []
    ) {
      self.name = name
      self.source = source.path
      self.byteCount = byteCount
      self.sha256 = sha256
      self.kind = kind
      self.imports = imports
      self.aliases = aliases
    }

    init(_ selected: ReviewedQemuResource, kind: Kind = .data, imports: [String] = []) {
      self.init(
        name: selected.url.lastPathComponent, source: selected.url,
        byteCount: selected.byteCount, sha256: selected.sha256, kind: kind, imports: imports)
    }
  }

  let schemaVersion = 1
  let files: [File]
  let systemImports: [String]

  static func reviewed(projectRoot: URL) throws -> Self {
    let fixture = VMConfiguration(
      name: "Windows runtime build inputs", guest: .windows11, backend: .qemuHVF,
      cpuCount: 2, memoryBytes: 4 << 30, diskBytes: 64 << 30)
    let runtime = try QemuRegisteredCatalog.acceleratedDisplayEvaluation(
      for: fixture, projectRoot: projectRoot)
    try runtime.verify()
    guard let renderServer = runtime.renderServer, let keyboardMap = runtime.keyboardMap else {
      throw VMError(
        .invalidConfiguration, "The Windows runtime catalogue is incomplete.",
        recovery: "Restore the reviewed renderer and keymap build inputs.")
    }
    let executables = [
      File(runtime.runtimeQemu, kind: .qemu, imports: runtime.qemuImports),
      File(try runtime.creation.resource(.swtpm), kind: .executable, imports: runtime.swtpmImports),
      File(
        name: renderServer.url.lastPathComponent, source: renderServer.url,
        byteCount: renderServer.byteCount, sha256: renderServer.sha256,
        kind: .executable, imports: renderServer.imports),
    ]
    let data = [
      File(try runtime.creation.resource(.firmware)),
      File(try runtime.creation.resource(.enUsKeymap)),
      File(keyboardMap),
    ]
    let libraries = runtime.libraries.map {
      File(
        name: $0.url.lastPathComponent, source: $0.url, byteCount: $0.byteCount,
        sha256: $0.sha256, kind: .library, imports: $0.dependencies, aliases: $0.importPaths)
    }
    return Self(
      files: (executables + data + libraries).sorted { $0.name < $1.name },
      systemImports: runtime.systemImports.sorted())
  }
}
