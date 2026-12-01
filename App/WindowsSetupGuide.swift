// SPDX-License-Identifier: LicenseRef-macOpenVM-Source-1.0
import BackendAPI
import SwiftUI

struct WindowsSetupGuideButton: View {
  @Environment(\.openWindow) private var openWindow
  var title = "Windows Setup & Drivers…"

  var body: some View {
    Button(title, systemImage: "questionmark.circle") {
      openWindow(id: "windows-setup")
    }
  }
}

/// Help stays available beside a running guest. Configuration remains in
/// the existing stopped-VM settings and Guest Tools windows.
@MainActor struct WindowsSetupGuide: View {
  @ObservedObject var session: DesktopSession

  var body: some View {
    ScrollView {
      VStack(alignment: .leading, spacing: 20) {
        Text("Windows Setup & Drivers").font(.largeTitle.weight(.semibold))
          .accessibilityAddTraits(.isHeader)
        Text("Use your Windows 11 ARM64 ISO. Guest Tools supplies the matching drivers separately.")
          .font(.callout).vmSupportingText()
        if let configuration = session.configuration, session.usesWindowsDriverDisc {
          VMContentCard("Selected VM: \(configuration.name)") {
            LabeledContent("Networking") {
              Text(configuration.network == .shared ? "Shared" : "Disconnected — no adapter")
            }
            LabeledContent("Driver disc") {
              Text(configuration.supportMedia == nil ? "Not attached" : "Attached")
            }
            Text(
              "These are the saved settings. Windows driver installation and internet access must be checked inside Windows."
            )
            .font(.caption).vmSupportingText()
          }
        }
        VMContentCard("1. Enable the network adapter") {
          Text(
            "Windows 11 Home and Pro for personal use require internet access and a Microsoft account during setup."
          )
          if let url = URL(
            string: "https://www.microsoft.com/en-us/windows/windows-11-specifications")
          {
            Link("Windows 11 setup requirements", destination: url)
          }
          if session.usesWindowsDriverDisc {
            Button("Open Networking Settings…", systemImage: "network") {
              session.showWindowsSetupNetworkSettings()
            }
            .vmGlassControl().disabled(!session.canEditNetworkSettings)
          }
          Text(
            "With the Windows VM stopped, open Machine → Networking Settings, select Shared, and save."
          )
          Text(
            "Shared networking lets Windows use your local network and internet connection. Disconnected removes the adapter, so a driver alone cannot get Windows online."
          )
          .font(.callout).vmSupportingText()
        }
        VMContentCard("2. Attach the driver disc") {
          WindowsGuestToolsButton().vmGlassControl()
          Text(
            "While the VM is stopped, open Guest Tools and choose Prepare Guest Tools."
          )
          Text(
            "The app selects the matching disc when it is available. You do not need to find a folder on your Mac."
          )
          .font(.callout).vmSupportingText()
        }
        VMContentCard("3. Start Windows Setup") {
          Text("Start the VM and press Return at the prompt to boot from CD or DVD.")
          Text(
            "If the prompt expires, press Return to open the firmware boot menu. Choose the first USB drive and press Return again when Windows asks to boot from the DVD."
          )
          .font(.callout).vmSupportingText()
        }
        VMContentCard("4. Install the network driver in Windows") {
          Text(
            "At “Let’s connect you to a network”, choose Install driver. Browse to the driver disc, open drivers → netkvm, and select that folder."
          )
          Text(
            "The drive letter can vary. Keep any “Include subfolders” option selected. After Windows installs the driver, wait for a connection and choose Next."
          )
          .font(.callout).vmSupportingText()
          Text(
            "This provides a virtual Ethernet connection; you do not choose your Mac’s Wi-Fi network inside Windows."
          )
          .font(.callout).vmSupportingText()
        }
        VMContentCard("Install all matching drivers") {
          Text(
            "At the Windows desktop, open Install macOpenVM Tools from the Guest Tools disc. Choose Install once to set up networking, guest communication when available, and the graphics driver for this VM."
          )
          Text(
            "If graphics says Not detected, setup is incomplete. Choose Restart in Windows, then retry."
          )
          .font(.callout).vmSupportingText()
        }
        VMContentCard("Keep storage efficient") {
          Text(
            "New VMs use a sparse disk: the capacity limit is not space reserved on your Mac. CPU and memory start with recommendations for your Mac."
          )
          Text(
            "In Guest Tools, leave Save disk space selected to turn off Windows hibernation and Fast Startup and reclaim unused blocks. This preserves paging, Windows Recovery and your files. Use Storage settings in the installer to inspect Windows disk usage."
          )
          .font(.callout).vmSupportingText()
        }
        VMContentCard("Use added disk space") {
          WindowsStorageGuideButton().vmGlassControl()
        }
        VMContentCard("Driver downloads") {
          if let url = URL(
            string:
              "https://github.com/alexanderisgood/macOpenVM/releases/tag/windows-arm64-virtio-0.1.302-1"
          ) {
            Link("Download ARM64 drivers", destination: url)
          }
          Text(
            "The driver preview includes NetKVM networking, VirtIO serial and basic VirtIO display drivers, with licenses and checksums. Install only drivers for devices your VM provides."
          )
          .font(.callout).vmSupportingText()
          Text(
            "The ZIP contains standalone drivers. To attach a disc, choose Prepare Guest Tools in macOpenVM."
          )
          .font(.callout).vmSupportingText()
        }
      }
      .textSelection(.enabled)
      .padding(24)
      .frame(maxWidth: 720, alignment: .leading)
      .frame(maxWidth: .infinity)
    }
    .frame(minWidth: 480, minHeight: 360)
    .background(Color(nsColor: .windowBackgroundColor))
  }
}

struct WindowsStorageGuideButton: View {
  @Environment(\.openWindow) private var openWindow

  var body: some View {
    Button("Use Added Space in Windows…") { openWindow(id: "windows-storage") }
  }
}

struct WindowsStorageGuide: View {
  var body: some View {
    ScrollView {
      VStack(alignment: .leading, spacing: 16) {
        Text("Use added space in Windows")
          .font(.title.weight(.semibold)).accessibilityAddTraits(.isHeader)
        Text(
          "In Windows, right-click Start and choose Disk Management. Find the disk containing the C: drive."
        )
        VMContentCard("Unallocated space is immediately after C:") {
          Text("Right-click C: and choose Extend Volume. Use the default size and select Finish.")
        }
        VMContentCard("A recovery partition is between C: and the added space") {
          Text(
            "Right-click the black Unallocated block and choose New Simple Volume. Keep the default size, drive letter and NTFS format. Select Finish and open File Explorer to see the new drive under This PC."
          )
        }
        Text("If the added space is missing, choose Action → Rescan Disks in Disk Management.")
          .font(.callout).vmSupportingText()
      }
      .padding(24)
      .frame(maxWidth: .infinity, alignment: .leading)
    }
    .frame(minWidth: 420, minHeight: 320)
  }
}
