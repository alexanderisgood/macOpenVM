// SPDX-License-Identifier: LicenseRef-macOpenVM-Source-1.0
import CoreGraphics
import VMCore

/// Live host presentation choices. These are independent of the VM's saved
/// graphics device, guest resolution and Windows display scaling settings.
struct GuestPresentationSettings: Equatable, Sendable {
  var scaling: GuestDisplayScaling = .fit
  var sharpeningEnabled = false

  /// Pixel replication is exact only at aligned, uniform whole-number scales.
  static func hasAlignedWholePixels(source: CGSize, viewport: CGRect) -> Bool {
    guard source.width > 0, source.height > 0 else { return false }
    let x = viewport.width / source.width
    let y = viewport.height / source.height
    let epsilon = 0.000_01
    return x >= 1 && abs(x - x.rounded()) < epsilon && abs(y - x) < epsilon
      && abs(viewport.minX - viewport.minX.rounded()) < epsilon
      && abs(viewport.minY - viewport.minY.rounded()) < epsilon
  }
}
