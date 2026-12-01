// SPDX-License-Identifier: LicenseRef-macOpenVM-Source-1.0
import BackendAPI
import Foundation
import SwiftUI

@MainActor struct DiskCapacitySettingsView: View {
  @ObservedObject var session: DesktopSession
  let configuration: VMConfiguration
  private let nonce: UUID
  @StateObject private var draft: DiskCapacityDraft
  @State private var hostFreeBytes: Int?

  init(session: DesktopSession, configuration: VMConfiguration) {
    self.session = session
    self.configuration = configuration
    nonce = session.diskCapacityDraftNonce
    _draft = StateObject(wrappedValue: DiskCapacityDraft(configuration: configuration))
  }

  var body: some View {
    VMGlassGroup {
      VStack(alignment: .leading, spacing: 20) {
        Text("Expand Storage").font(.title.weight(.semibold))
          .accessibilityAddTraits(.isHeader)
        Text(configuration.name).font(.headline)
        VMContentCard {
          LabeledContent("Current disk size", value: draft.currentCapacityDescription)
          if draft.currentWholeGiB >= DiskCapacityDraft.maximumGiB {
            Text("This disk has reached the 2,048 GiB limit.")
              .font(.callout).vmSupportingText()
          } else {
            if !draft.quickAdditionsGiB.isEmpty {
              LabeledContent("Add space") {
                HStack(spacing: 8) {
                  ForEach(draft.quickAdditionsGiB, id: \.self) { amount in
                    Button("+\(amount) GiB") {
                      draft.capacityGiBText = String(draft.currentWholeGiB + amount)
                    }
                    .vmGlassControl().accessibilityLabel("Add \(amount) GiB")
                  }
                }
              }
            }
            LabeledContent("New total (GiB)") {
              TextField("New total (GiB)", text: $draft.capacityGiBText)
                .accessibilityLabel("New disk size in GiB").frame(width: 100)
            }
            if !draft.capacityGiBText.isEmpty, let message = draft.inputError {
              Label(message, systemImage: "exclamationmark.triangle")
                .font(.callout).fixedSize(horizontal: false, vertical: true)
            }
          }
          Divider()
          if let hostFreeBytes {
            LabeledContent(
              "Free on the Mac volume",
              value: ByteCountFormatter.string(
                fromByteCount: Int64(hostFreeBytes), countStyle: .file))
          }
          Text("The disk file grows on your Mac as the VM writes data.")
            .font(.caption).vmSupportingText()
        }
        Group {
          if configuration.guest == .windows11 {
            Text("After expanding, use the added space in Windows Disk Management.")
          } else {
            Text("After expanding, extend the partition and file system inside Linux.")
          }
        }
        .font(.callout).vmSupportingText().fixedSize(horizontal: false, vertical: true)
        if let message = session.diskCapacityError {
          Label(message, systemImage: "exclamationmark.triangle")
            .font(.callout).fixedSize(horizontal: false, vertical: true)
        }
        HStack {
          Menu("Advanced") {
            Button("Disk Compatibility…") { session.showDiskMetadataUpgrade(draft: nonce) }
              .disabled(!session.canInspectDiskMetadata)
          }
          .menuStyle(.button).fixedSize()
          Spacer()
          if session.preparing {
            ProgressView().controlSize(.small).accessibilityLabel("Expanding the virtual disk")
          }
          Button("Cancel") { session.cancelDiskCapacitySettings(draft: nonce) }
            .vmGlassControl().keyboardShortcut(.cancelAction)
          Button("Expand Disk…") { draft.confirmationTarget = try? draft.prepared() }
            .vmGlassControl(prominent: true).keyboardShortcut(.defaultAction)
            .disabled(draft.inputError != nil || !session.canSaveDiskCapacity)
        }
      }
      .padding(28).textFieldStyle(.roundedBorder).disabled(session.preparing)
    }
    .frame(width: 570).background(Color(nsColor: .windowBackgroundColor))
    .task { hostFreeBytes = session.diskVolumeAvailableBytes }
    .interactiveDismissDisabled(session.preparing)
    .confirmationDialog(
      "Expand this VM’s disk?",
      isPresented: Binding(
        get: { draft.confirmationTarget != nil }, set: { if !$0 { draft.confirmationTarget = nil } }
      ), titleVisibility: .visible
    ) {
      if let target = draft.confirmationTarget {
        Button("Expand to \(DiskCapacityDraft.capacityDescription(bytes: target))") {
          draft.confirmationTarget = nil
          session.saveDiskCapacity(targetBytes: target, draft: nonce)
        }
      }
      Button("Cancel", role: .cancel) { draft.confirmationTarget = nil }
    } message: {
      Text("The virtual disk is currently \(draft.currentCapacityDescription).")
    }
  }
}
