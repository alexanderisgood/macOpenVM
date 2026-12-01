// SPDX-License-Identifier: Apache-2.0
import AppKit
import BackendAPI
import Foundation
import Testing

@testable import MacOpenVMApp
@testable import Qemu

@Suite(.serialized) struct SharedFrameFilteringTests {
  @Test @MainActor func onlyAlignedWholePixelScalingUsesNearest() {
    let source = CGSize(width: 64, height: 64)
    for (rect, expected) in [
      (CGRect(x: 0, y: 0, width: 64, height: 64), true),
      (CGRect(x: 4, y: 8, width: 128, height: 128), true),
      (CGRect(x: 0.5, y: 0, width: 64, height: 64), false),
      (CGRect(x: 0, y: 0, width: 32, height: 32), false),
      (CGRect(x: 0, y: 0, width: 96, height: 96), false),
      (CGRect(x: 0, y: 0, width: 128, height: 64), false),
    ] {
      #expect(
        GuestPresentationSettings.hasAlignedWholePixels(source: source, viewport: rect) == expected)
    }
    #expect(!GuestPresentationSettings.hasAlignedWholePixels(source: .zero, viewport: .zero))
  }

  @Test @MainActor func replacementRendererReusesBothPipelines() async throws {
    let first = try SharedFrameMetalRenderer()
    defer { first.close() }
    try await first.configureDrawableRetryValidation(acquire: { false })
    let original = await first.planePipelineIdentitiesForValidation()
    try #require(original.count == 2 && original[0] != original[1])

    let replacement = try SharedFrameMetalRenderer()
    defer { replacement.close() }
    try await replacement.configureDrawableRetryValidation(acquire: { false })
    #expect(await replacement.planePipelineIdentitiesForValidation() == original)
  }

  @Test @MainActor func replacementRendererReusesSharpeningPipeline() async throws {
    let first = try SharedFrameMetalRenderer()
    defer { first.close() }
    try await first.configureDrawableRetryValidation(acquire: { false })
    first.setSharpeningEnabled(true)
    let firstDeadline = ContinuousClock.now + .seconds(5)
    var firstIdentity: ObjectIdentifier?
    while firstIdentity == nil, ContinuousClock.now < firstDeadline {
      firstIdentity = await first.sharpeningPipelineIdentityForValidation()
      if firstIdentity == nil { try await Task.sleep(for: .milliseconds(5)) }
    }
    let original = try #require(firstIdentity)

    let replacement = try SharedFrameMetalRenderer()
    defer { replacement.close() }
    try await replacement.configureDrawableRetryValidation(acquire: { false })
    replacement.setSharpeningEnabled(true)
    let replacementDeadline = ContinuousClock.now + .seconds(5)
    var replacementIdentity: ObjectIdentifier?
    while replacementIdentity == nil, ContinuousClock.now < replacementDeadline {
      replacementIdentity = await replacement.sharpeningPipelineIdentityForValidation()
      if replacementIdentity == nil { try await Task.sleep(for: .milliseconds(5)) }
    }
    #expect(replacementIdentity == original)
  }

  @Test(arguments: [32, 64, 128]) @MainActor
  func basicDisplayFiltersFractionalFitAndPreservesWholePixels(side: Int) throws {
    var source = Data()
    for y in 0..<64 {
      for x in 0..<64 {
        let value: UInt8 = (x + y).isMultiple(of: 2) ? 0 : 255
        source.append(contentsOf: [value, value, value, 255])
      }
    }
    let colorSpace = try #require(CGColorSpace(name: CGColorSpace.sRGB))
    let context = try #require(
      CGContext(
        data: nil, width: side, height: side, bitsPerComponent: 8, bytesPerRow: side * 4,
        space: colorSpace, bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue))
    let view = RfbGuestView(frame: CGRect(x: 0, y: 0, width: side, height: side))
    let scale = view.convertToBacking(view.bounds).width / CGFloat(side)
    try #require(scale > 0)
    view.setFrameSize(CGSize(width: CGFloat(side) / scale, height: CGFloat(side) / scale))
    context.scaleBy(x: scale, y: scale)
    view.update(
      frame: RFBFrame(
        connectionEpoch: UUID(), sequence: 1, size: PixelSize(width: 64, height: 64),
        rgbaData: source))
    NSGraphicsContext.saveGraphicsState()
    defer { NSGraphicsContext.restoreGraphicsState() }
    NSGraphicsContext.current = NSGraphicsContext(cgContext: context, flipped: true)
    view.draw(view.bounds)

    let storage = try #require(context.data).assumingMemoryBound(to: UInt8.self)
    let row = side / 2
    let values = (0..<side).map { storage[(row * side + $0) * 4] }
    if side == 32 {
      #expect(values.allSatisfy { (127...128).contains($0) })
    } else {
      let scale = side / 64
      #expect(Set(values) == [0, 255])
      #expect(
        values.enumerated().allSatisfy { x, value in
          value == ((x / scale).isMultiple(of: 2) ? values[0] : 255 - values[0])
        })
    }
  }

  /// Actual production pipelines render a public generated checkerboard.
  /// A half-size image must average it instead of aliasing to black or white.
  @Test(arguments: [32, 64, 96, 128]) @MainActor
  func nativeIntegerAndFractionalPixels(side: Int) async throws {
    let size = CGSize(width: side + 8, height: side + 8)
    let renderer = try SharedFrameMetalRenderer(presentationActive: true)
    defer { renderer.close() }
    try await renderer.configureDrawableRetryValidation(
      acquire: { true }, drawableSize: { size }, checkerboard: true)
    renderer.redraw(
      drawableSize: size, viewport: CGRect(x: 4, y: 4, width: side, height: side))
    let deadline = ContinuousClock.now + .seconds(5)
    while await renderer.drawableRetryStateForValidation().draws == 0,
      ContinuousClock.now < deadline
    { try await Task.sleep(for: .milliseconds(5)) }
    let bytes = try #require(await renderer.generatedDrawableBytesForValidation())
    var intermediate = 0
    for y in 0..<(side + 8) {
      for x in 0..<(side + 8) {
        let offset = (y * (side + 8) + x) * 4
        let value = bytes[offset]
        try #require(bytes[offset + 3] == 255)
        try #require(bytes[offset + 1] == value && bytes[offset + 2] == value)
        if x < 4 || y < 4 || x >= side + 4 || y >= side + 4 {
          try #require(value == 0)
        } else if side == 32 {
          try #require((127...128).contains(value))
        } else if side == 64 || side == 128 {
          let scale = side / 64
          let expected: UInt8 = ((x - 4) / scale + (y - 4) / scale).isMultiple(of: 2) ? 0 : 255
          try #require(value == expected)
        } else if value > 0 && value < 255 {
          intermediate += 1
        }
      }
    }
    if side == 96 { #expect(intermediate > side * side / 2) }
  }
}
