// SPDX-License-Identifier: Apache-2.0
import AppKit
import Darwin

@testable import BackendTests

@MainActor final class PresentationApplication: NSObject, NSApplicationDelegate {
  func applicationDidFinishLaunching(_ notification: Notification) {
    Task { @MainActor in
      do {
        let trials = [(60, 3), (120, 3), (120, 2), (120, 2), (120, 3)]
        for (rate, drawables) in trials {
          try await SharedFrameClientTests().measureVisibleSharedFrameDelivery(
            rate: rate, drawableCount: drawables)
        }
        exit(0)
      } catch {
        FileHandle.standardError.write(Data("Display benchmark failed: \(error)\n".utf8))
        exit(1)
      }
    }
  }
}

@main struct Main {
  @MainActor static func main() {
    let application = NSApplication.shared
    let delegate = PresentationApplication()
    application.delegate = delegate
    application.setActivationPolicy(.regular)
    withExtendedLifetime(delegate) { application.run() }
  }
}
