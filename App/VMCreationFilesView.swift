// SPDX-License-Identifier: LicenseRef-macOpenVM-Source-1.0
import SwiftUI

struct VMCreationFilesView: View {
  @ObservedObject var session: DesktopSession
  let nonce: UUID
  let profile: InstallationISO
  @Binding var name: String
  @Binding var image: URL?
  @Binding var destination: URL?

  var body: some View {
    VMContentCard("Installation image") {
      HStack(spacing: 14) {
        VStack(alignment: .leading, spacing: 4) {
          Label(
            profile == .windows ? "Windows 11 ARM64" : "Linux ARM64",
            systemImage: profile == .windows ? "rectangle.split.2x2" : "terminal"
          )
          .font(.callout.weight(.semibold))
          Text(image?.lastPathComponent ?? "Choose an ARM64 installation ISO")
            .font(.callout).vmSupportingText().lineLimit(2).truncationMode(.middle)
            .help(image?.path ?? "Select an ISO")
        }
        .frame(maxWidth: .infinity, alignment: .leading)
        Button(image == nil ? "Choose ISO…" : "Change ISO…") {
          session.chooseCreationDraftLocation(
            folder: false, title: "Choose an installation ISO", nonce: nonce, expectedImage: profile
          ) { image = $0 }
        }
        .vmGlassControl()
      }
    }
    VMContentCard("Name & location") {
      TextField("VM name", text: $name).accessibilityLabel("VM name")
      HStack(spacing: 14) {
        Text(destination?.path ?? "Choose where to save the VM")
          .font(.callout).vmSupportingText().lineLimit(2).truncationMode(.middle)
          .frame(maxWidth: .infinity, alignment: .leading)
          .help(destination?.path ?? "Choose the parent folder for a new VM")
        Button("Choose folder…", systemImage: "folder") {
          session.chooseCreationDraftLocation(folder: true, nonce: nonce) { destination = $0 }
        }
        .vmGlassControl()
      }
    }
  }
}
