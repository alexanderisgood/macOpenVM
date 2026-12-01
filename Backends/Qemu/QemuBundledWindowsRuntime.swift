// SPDX-License-Identifier: LicenseRef-macOpenVM-Source-1.0
import BackendAPI
import Darwin
import Foundation
import Security

enum BundledWindowsVulkan {
  static let icdName = "KosmicKrisp_icd.json"
  static let icdBytes: UInt64 = 143
  static let icdSHA256 = "14cf41694f3ab1ac5662bed679c4a4b4ba8903ba3305e079ac98462e67fcd7d7"
  static let libraryNames: Set<String> = [
    "libvulkan.1.dylib", "libmacopenvm-vulkan-kosmickrisp.dylib", "libSPIRV-Tools.dylib",
  ]
}

/// The app's own code seal supplies the expected runtime bytes. The VM folder,
/// environment, and current working directory cannot select this directory.
struct QemuBundledWindowsRuntime {
  private struct Manifest: Decodable {
    let schemaVersion: Int
    let minimumHostMajorVersion: Int?
    let experimentalVulkan: Bool?
    let files: [String: File]
  }

  private struct File: Decodable {
    enum Kind: String, Decodable { case qemu, executable, library, data }
    let kind: Kind
    let bytes: UInt64
    let sha256: String
    let imports: [String]
  }

  private let root: URL
  private let manifest: Manifest

  private var requiredHostMajorVersion: Int {
    manifest.minimumHostMajorVersion ?? ReviewedQemuCreationResources.minimumHostMajorVersion
  }

  static func current() throws -> Self? {
    // Foundation may identify a command-line helper as its own main bundle.
    // Resolve the actual executable location for both the desktop and worker.
    var path = [CChar](repeating: 0, count: Int(PATH_MAX))
    var count = UInt32(path.count)
    guard _NSGetExecutablePath(&path, &count) == 0,
      let physicalPath = realpath(&path, nil)
    else { throw registeredQemuFailure() }
    defer { free(physicalPath) }
    // Foundation can shorten /private/tmp to /tmp. The reviewed file reader
    // rejects symbolic-link ancestry, so keep the physical spelling.
    let executable = URL(fileURLWithPath: String(cString: physicalPath))
    let macOS = executable.deletingLastPathComponent()
    let contents = macOS.deletingLastPathComponent()
    let app = contents.deletingLastPathComponent()
    guard macOS.lastPathComponent == "MacOS", contents.lastPathComponent == "Contents",
      app.pathExtension == "app", let bundle = Bundle(url: app),
      bundle.object(forInfoDictionaryKey: "MVOHasWindowsRuntime") as? Bool == true
    else { return nil }

    var code: SecStaticCode?
    var requirement: SecRequirement?
    guard SecStaticCodeCreateWithPath(app as CFURL, [], &code) == errSecSuccess, let code,
      SecRequirementCreateWithString("identifier \"local.macOpenVM\"" as CFString, [], &requirement)
        == errSecSuccess, let requirement,
      SecStaticCodeCheckValidity(code, SecCSFlags(rawValue: kSecCSStrictValidate), requirement)
        == errSecSuccess
    else { throw registeredQemuFailure() }
    let resources = contents.appendingPathComponent("Resources", isDirectory: true)
    let root = resources.appendingPathComponent("WindowsRuntime", isDirectory: true)
    let descriptor = root.appendingPathComponent("runtime-manifest.json")
    let bytes = try RegisteredQemuIO.read(descriptor, maximum: 64 * 1024, mode: nil)
    guard let manifest = try? JSONDecoder().decode(Manifest.self, from: bytes),
      manifest.schemaVersion == 1, (7...38).contains(manifest.files.count),
      (manifest.minimumHostMajorVersion ?? ReviewedQemuCreationResources.minimumHostMajorVersion)
        == ReviewedQemuCreationResources.advertisedHostMajorVersion(in: bundle),
      manifest.files.allSatisfy({ name, file in
        ReviewedQemuLaunchResources.validFileName(name)
          && (1...134_217_728).contains(file.bytes) && registeredDigestShape(file.sha256)
          && file.imports.count <= 64
      }),
      SecStaticCodeCheckValidity(code, SecCSFlags(rawValue: kSecCSStrictValidate), requirement)
        == errSecSuccess
    else { throw registeredQemuFailure() }
    return Self(root: root, manifest: manifest)
  }

  func resources(
    legacy: ReviewedQemuCreationResources, profile: QemuGuestToolsCatalog.Profile,
    supportImage: ReviewedQemuSupportImage? = nil
  ) throws -> ReviewedQemuLaunchResources {
    func file(_ name: String, _ kind: File.Kind) throws -> File {
      guard let entry = manifest.files[name], entry.kind == kind else {
        throw registeredQemuFailure()
      }
      return entry
    }
    func asset(
      _ role: QemuCreationResourceRole, _ name: String, kind: File.Kind = .data
    ) throws -> ReviewedQemuResource {
      let entry = try file(name, kind)
      return ReviewedQemuResource(
        role: role, url: root.appendingPathComponent(name), byteCount: entry.bytes,
        sha256: entry.sha256)
    }
    let qemuName = "qemu-system-aarch64"
    let qemu = try asset(.qemu, qemuName, kind: .qemu)
    let swtpm = try asset(.swtpm, "swtpm", kind: .executable)
    let firmware = try asset(.firmware, "firmware-code-64m.fd")
    let keymap = try asset(.enUsKeymap, "en-us")
    let serverName = "virgl_render_server"
    let server = try file(serverName, .executable)
    let hasVulkan = manifest.experimentalVulkan == true
    let vulkanNames = BundledWindowsVulkan.libraryNames.union([BundledWindowsVulkan.icdName])
    let presentVulkanNames = vulkanNames.intersection(manifest.files.keys)
    if hasVulkan {
      guard presentVulkanNames == vulkanNames else { throw registeredQemuFailure() }
      let icd = try file(BundledWindowsVulkan.icdName, .data)
      guard icd.bytes == BundledWindowsVulkan.icdBytes,
        icd.sha256 == BundledWindowsVulkan.icdSHA256,
        icd.imports.isEmpty
      else { throw registeredQemuFailure() }
      for name in BundledWindowsVulkan.libraryNames.union(["libvirglrenderer.1.dylib"]) {
        _ = try file(name, .library)
      }
    } else if !presentVulkanNames.isEmpty {
      throw registeredQemuFailure()
    }
    let libraries = manifest.files.sorted { $0.key < $1.key }.compactMap { name, entry in
      guard entry.kind == .library else { return nil as ReviewedQemuLibrary? }
      return ReviewedQemuLibrary(
        url: root.appendingPathComponent(name), byteCount: entry.bytes, sha256: entry.sha256,
        importPaths: ["@loader_path/" + name], dependencies: entry.imports)
    }
    for required in ["libepoxy.0.dylib", "libEGL.dylib", "libGLESv2.dylib", "libdxmt-native.dylib"]
    {
      _ = try file(required, .library)
    }
    let variables: Data
    if manifest.files[QemuWindowsSecureBoot.filename] != nil {
      let seed = try file(QemuWindowsSecureBoot.filename, .data)
      guard seed.bytes == QemuWindowsSecureBoot.seedBytes,
        seed.sha256 == QemuWindowsSecureBoot.seedSHA256, seed.imports.isEmpty
      else { throw registeredQemuFailure() }
      variables = try RegisteredQemuIO.reviewed(
        root.appendingPathComponent(QemuWindowsSecureBoot.filename),
        count: seed.bytes, sha256: seed.sha256)
    } else {
      variables = Data()
    }
    let creation = try ReviewedQemuCreationResources(
      resources: [qemu, swtpm, firmware, keymap], uefiVariablesTemplate: variables,
      legacyBundleIdentity: legacy.resources,
      requiredHostMajorVersion: requiredHostMajorVersion)
    let imports = manifest.files.values.flatMap(\.imports)
    let system = Set(
      imports.filter { $0.hasPrefix("/usr/lib/") || $0.hasPrefix("/System/Library/") })
    let accelerated = profile == .accelerated
    return try ReviewedQemuLaunchResources(
      creation: creation, libraries: libraries, qemuImports: file(qemuName, .qemu).imports,
      swtpmImports: file("swtpm", .executable).imports, systemImports: system,
      runtimeQemu: qemu, supportsShared: true, supportImage: supportImage,
      renderServer: ReviewedQemuRenderServer(
        url: root.appendingPathComponent(serverName), byteCount: server.bytes,
        sha256: server.sha256,
        imports: server.imports),
      keyboardMap: accelerated ? asset(.enUsKeymap, "en-gb") : nil,
      sharedFrameTransport: accelerated, audioOutput: accelerated ? .coreAudioHDAV1 : nil,
      coLocatedDirectory: root, bundledVulkan: hasVulkan)
  }

  func supportImage(
    for selection: String?, profile: QemuGuestToolsCatalog.Profile, projectRoot: URL
  ) throws -> ReviewedQemuSupportImage? {
    guard let selection else { return nil }
    let carriers = try QemuGuestToolsCatalog.images(
      for: profile, projectRoot: projectRoot, bundleResources: root.deletingLastPathComponent())
    if let image = carriers.first(where: { $0.url.path == selection }) { return image }
    guard let bundled = carriers.first else { throw registeredQemuFailure() }
    return try bundled.acceptingPreviousBundlePath(selection)
  }
}
