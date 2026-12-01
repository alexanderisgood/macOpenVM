// SPDX-License-Identifier: LicenseRef-macOpenVM-Source-1.0
import BackendAPI
import Foundation
import Qemu
import SwiftUI

/// Source-qualified creation surface. Its entry is enabled only by the reviewed ordinary lane.
@MainActor struct WindowsCreationView: View {
  @ObservedObject var session: DesktopSession
  private let nonce: UUID
  @StateObject private var draft: WindowsCreationDraft
  @StateObject private var capacity = CreationStorageAdvisor()
  private let resources: ReviewedQemuCreationResources
  private let host = HostResources.current

  init(session: DesktopSession, resources: ReviewedQemuCreationResources) {
    self.session = session
    nonce = session.creationDraftNonce
    self.resources = resources
    let draft = WindowsCreationDraft(host: .current)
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
              session: session, nonce: nonce, profile: .windows, name: $draft.name,
              image: $draft.media, destination: $draft.parent)
            VMContentCard("Hardware & storage") {
              LabeledContent("Disk capacity (GiB)") {
                TextField("Disk capacity (GiB)", text: $draft.diskGiBText)
                  .accessibilityLabel("Disk capacity in GiB").frame(width: 140)
              }
              Text(
                "Windows requires at least 64 GiB. The disk file grows as Windows writes data, up to the limit you choose."
              )
              .font(.caption).vmSupportingText()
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
                Text("Windows requires at least 2 virtual CPUs and 4 GiB of memory.")
                  .font(.caption).vmSupportingText()
              }
              if let message = draft.numericError(host: host) {
                Label(message, systemImage: "exclamationmark.triangle")
                  .font(.callout).fixedSize(horizontal: false, vertical: true)
                  .accessibilityLabel("Hardware input error: \(message)")
              }
              if resources.secureBootEnabled {
                LabeledContent("Secure Boot", value: "Enabled")
              }
            }
            VMContentCard("Networking") {
              Text("The new VM starts disconnected.").font(.callout)
              Text(
                "For online Windows Setup, create the VM, then choose Networking Settings and Install Guest Tools from the Machine menu."
              )
              .font(.callout).vmSupportingText()
              WindowsSetupGuideButton().vmGlassControl()
            }
          }
          .textFieldStyle(.roundedBorder).controlSize(.large)
          .frame(maxWidth: 740, alignment: .leading).padding(28)
          .frame(maxWidth: .infinity)
        }
        Divider()
        HStack(spacing: 12) {
          Button("Cancel") { session.cancelCreation(nonce: nonce) }.vmGlassControl()
            .keyboardShortcut(
              .cancelAction)
          Spacer()
          if session.preparing {
            ProgressView().controlSize(.small).accessibilityLabel("Preparing the new VM")
          }
          Button("Create VM", systemImage: "plus") { create() }
            .vmGlassControl(prominent: true).keyboardShortcut(.return)
            .disabled(
              draft.numericError(host: host) != nil
                || draft.name.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
                || draft.media == nil || draft.parent == nil
                || !capacity.canCreate(in: draft.parent))
        }.padding(.horizontal, 28).padding(.vertical, 18)
      }
    }
    .frame(maxWidth: .infinity, maxHeight: .infinity)
    .background(Color(nsColor: .windowBackgroundColor)).disabled(session.preparing)
  }

  private func create() {
    guard session.creationDraftIsAvailable(nonce: nonce), capacity.canCreate(in: draft.parent)
    else { return }
    do {
      let prepared = try draft.prepared(host: host)
      session.createWindowsVM(
        prepared.configuration, in: prepared.destination, resources: resources, nonce: nonce)
    } catch {
      session.reportCreationError(
        (error as? VMError)?.errorDescription ?? "Review the Windows VM settings.", nonce: nonce)
    }
  }
}
