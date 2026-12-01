// SPDX-License-Identifier: LicenseRef-macOpenVM-Source-1.0
import BackendAPI
import Foundation
import SwiftUI

/// Only working Linux/EFI controls are exposed; Windows remains a separately gated path.
@MainActor struct LinuxCreationView: View {
  @ObservedObject var session: DesktopSession
  private let nonce: UUID
  @StateObject private var draft: LinuxCreationDraft
  @StateObject private var capacity = CreationStorageAdvisor()
  private let host = HostResources.current

  init(session: DesktopSession) {
    self.session = session
    nonce = session.creationDraftNonce
    let draft = LinuxCreationDraft(host: .current)
    draft.media = session.creationImage
    _draft = StateObject(wrappedValue: draft)
  }

  var body: some View {
    VMGlassGroup {
      VStack(spacing: 0) {
        ScrollView {
          VStack(alignment: .leading, spacing: 20) {
            Text("New VM").font(.largeTitle.weight(.semibold))
              .accessibilityAddTraits(.isHeader)
            VMCreationFilesView(
              session: session, nonce: nonce, profile: .linux, name: $draft.name,
              image: $draft.media, destination: $draft.parent)
            VMContentCard("Hardware & storage") {
              LabeledContent("Disk capacity (GiB)") {
                TextField("Disk capacity (GiB)", text: $draft.diskGiBText)
                  .accessibilityLabel("Disk capacity in GiB").frame(width: 140)
              }
              // Zero suppresses only the growth advisory; preparation parses the raw text again.
              CreationStorageCapacityView(
                advisor: capacity, parent: draft.parent, diskGiB: draft.parsedDiskGiB ?? 0)
              Divider()
              Text("\(draft.cpuCountText) CPUs · \(draft.memoryGiBText) GiB memory")
                .font(.callout.weight(.medium))
              DisclosureGroup("Customize hardware") {
                LabeledContent("Virtual CPUs") {
                  TextField("CPUs", text: $draft.cpuCountText)
                    .accessibilityLabel("Virtual CPUs").frame(width: 140)
                }
                LabeledContent("Memory (GiB)") {
                  TextField("Memory (GiB)", text: $draft.memoryGiBText)
                    .accessibilityLabel("Memory in GiB").frame(width: 140)
                }
                Text(
                  "This Mac has \(host.cpuCount) CPUs and \(host.memoryBytes / 1_073_741_824) GiB RAM. The VM can use up to half of the Mac’s memory."
                )
                .font(.caption).vmSupportingText()
              }
              if let message = draft.numericError(host: host) {
                Label(message, systemImage: "exclamationmark.triangle")
                  .font(.callout).fixedSize(horizontal: false, vertical: true)
                  .accessibilityLabel("Hardware input error: \(message)")
              }
            }
            VMContentCard("Networking") {
              Toggle("Enable shared networking (experimental)", isOn: $draft.sharedNetwork)
                .toggleStyle(.switch)
                .accessibilityLabel("Enable shared networking, experimental")
              Text(
                "Networking is disconnected by default. Shared networking permits guest outbound access."
              )
              .font(.caption).vmSupportingText()
            }
          }
          .textFieldStyle(.roundedBorder).controlSize(.large)
          .frame(maxWidth: 740, alignment: .leading)
          .padding(28)
          .frame(maxWidth: .infinity)
        }
        Divider()
        HStack(spacing: 12) {
          Button("Cancel") { session.cancelCreation(nonce: nonce) }
            .vmGlassControl().keyboardShortcut(.cancelAction)
          Spacer()
          if session.preparing {
            ProgressView().controlSize(.small).accessibilityLabel("Preparing the new VM")
          }
          Button("Create VM", systemImage: "plus") { create() }
            .vmGlassControl(prominent: true).keyboardShortcut(.return)
            .disabled(
              draft.numericError(host: host) != nil
                || draft.name.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
                || draft.media == nil
                || draft.parent == nil || !capacity.canCreate(in: draft.parent))
        }
        .padding(.horizontal, 28).padding(.vertical, 18)
      }
    }
    .frame(maxWidth: .infinity, maxHeight: .infinity)
    .background(Color(nsColor: .windowBackgroundColor))
    .disabled(session.preparing)
  }

  private func create() {
    guard session.creationDraftIsAvailable(nonce: nonce), capacity.canCreate(in: draft.parent)
    else { return }
    do {
      let prepared = try draft.prepared(host: host)
      session.createVM(prepared.configuration, in: prepared.destination, nonce: nonce)
    } catch {
      session.reportCreationError(
        (error as? VMError)?.errorDescription ?? "Review the Linux VM settings.", nonce: nonce)
    }
  }
}
