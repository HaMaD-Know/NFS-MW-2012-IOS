import SwiftUI
import UniformTypeIdentifiers

/// The "Import Your Game" panel (Milestone G1). Uses the iPadOS Files picker; see GameLibrary.
struct GameImportPanel: View {
    @ObservedObject private var library = GameLibrary.shared
    @State private var picking = false
    @State private var pickingImage = false
    @State private var showDetails = true

    var body: some View {
        VStack(alignment: .leading, spacing: 6) {
            Text("Import Your Game")
                .font(.headline)
            Text("Your own Xbox 360 copy of NFS Most Wanted (2012). Files stay on this iPad and are only read.")
                .font(.caption)
                .fixedSize(horizontal: false, vertical: true)
            Divider()
            Text(library.title)
                .font(.system(.body, design: .monospaced).bold())
            if !library.folderName.isEmpty {
                Text("Folder: \(library.folderName)")
                    .font(.caption)
            }
            if !library.message.isEmpty {
                Text(library.message)
                    .font(.callout)
                    .fixedSize(horizontal: false, vertical: true)
            }
            if library.busy {
                ProgressView()
            }
            HStack {
                Button("Choose Game Folder") {
                    pickingImage = false
                    picking = true
                }
                .buttonStyle(.borderedProminent)
                Button("Choose Disc Image") {
                    pickingImage = true
                    picking = true
                }
                .buttonStyle(.bordered)
            }
            .disabled(library.busy)
            HStack {
                Button("Verify Again") { library.verifyAgain() }
                Button("Forget Folder") { library.forget() }
            }
            .buttonStyle(.bordered)
            .disabled(library.busy)

            Divider()
            Text("For your personal build (uses the chosen folder or disc image)")
                .font(.caption)
            HStack {
                Button("Export game code") { library.exportMainFile() }
                Button("Make file list") { library.makeFileList() }
            }
            .buttonStyle(.bordered)
            .disabled(library.busy)
            if library.hasGame {
                HStack {
                    Button("▶ Play") { library.play() }
                        .buttonStyle(.borderedProminent)
                    Button("▶ Play (safe)") { library.play(safe: true) }
                        .buttonStyle(.bordered)
                    Button("⏱ Speed test") { library.play(speedTest: true) }
                        .buttonStyle(.bordered)
                    Button("📋 D3D log") { library.play(d3dLog: true) }
                        .buttonStyle(.bordered)
                }
                .disabled(library.busy)
                Text("Starts the game from your disc image. Connect the controller first. To stop, close the app. Play uses the speed changes; Play (safe) draws like 0.1.31, if Play shows a wrong picture or crashes. Speed test: drive in the open world for 3 minutes; every 20 s it switches between the new background export copy and the old one that waits for the GPU (the picture stays normal). D3D log: like Play, and also writes how often the game calls each graphics function per frame to rexglue/logs/d3d-calls.log (Metal renderer step).")
                    .font(.caption2)
                    .fixedSize(horizontal: false, vertical: true)
            } else {
                Text("This app has no game code. Build your personal app once from your own copy: tap Export game code, then follow Kit/README.md on the project page. The game code never goes into the public app.")
                    .font(.caption2)
                    .fixedSize(horizontal: false, vertical: true)
            }

            Divider()
            Text("Testing (synthetic data, no game content)\(library.testManifestActive ? " — test manifest ON" : "")")
                .font(.caption)
            HStack {
                Button("Importer self-test") { library.runSelfTest() }
                Menu("Make test data") {
                    Button("Complete") { library.makeTestFolder(variant: 0) }
                    Button("One file missing") { library.makeTestFolder(variant: 1) }
                    Button("One file damaged") { library.makeTestFolder(variant: 2) }
                    Button("A different game") { library.makeTestFolder(variant: 3) }
                    Divider()
                    Button("Disc image: complete") { library.makeTestImage(variant: 0) }
                    Button("Disc image: one file missing") { library.makeTestImage(variant: 1) }
                    Button("Disc image: one file damaged") { library.makeTestImage(variant: 2) }
                    Divider()
                    Button("Remove test data", role: .destructive) { library.removeTestData() }
                }
            }
            .buttonStyle(.bordered)
            .disabled(library.busy)

            if !library.details.isEmpty {
                Button(showDetails ? "Hide details" : "Show details (\(library.details.count))") {
                    showDetails.toggle()
                }
                .font(.caption)
                if showDetails {
                    ForEach(Array(library.details.suffix(22).enumerated()), id: \.offset) { _, line in
                        Text(line)
                            .font(.system(.caption2, design: .monospaced))
                            .lineLimit(3)
                    }
                }
            }
        }
        .frame(width: 430, alignment: .leading)
        .foregroundStyle(.white)
        .padding(14)
        .background(Color.black.opacity(0.55), in: RoundedRectangle(cornerRadius: 10))
        .fileImporter(isPresented: $picking,
                      allowedContentTypes: pickingImage ? [.data] : [.folder],
                      allowsMultipleSelection: false) { result in
            switch result {
            case .success(let urls):
                guard let url = urls.first else { return }
                if pickingImage {
                    library.choseImage(url)
                } else {
                    library.choseFolder(url)
                }
            case .failure(let error):
                ShellLog.shared.write("[import] Picker failed: \(error.localizedDescription)")
            }
        }
        .onAppear { library.restore() }
    }
}
