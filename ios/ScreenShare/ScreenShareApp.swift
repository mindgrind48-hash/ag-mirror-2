import SwiftUI
import ReplayKit
import Network

@main
struct AGMirrorApp: App {
    var body: some Scene {
        WindowGroup {
            ContentView()
                .preferredColorScheme(.dark)
        }
    }
}

struct DiscoveredPC: Identifiable, Hashable {
    let id: String
    let name: String
    let ip: String
    let detail: String
}

/// Discovers AG Mirror 2 Windows PCs (Bonjour + UDP beacon 5006),
/// pushes toggles to PC (TCP 5009), and listens for live updates FROM PC (TCP 5010).
final class PCBrowser: ObservableObject {
    @Published var pcs: [DiscoveredPC] = []
    var onRemoteSync: (([String: String]) -> Void)?

    private var browser: NWBrowser?
    private var udpListener: NWListener?
    private var syncListener: NWListener?
    private var found = [String: DiscoveredPC]()

    func start() {
        startBonjour()
        startBeacon()
        startSyncListener()
    }

    private func startBonjour() {
        browser?.cancel()
        let b = NWBrowser(for: .bonjour(type: "_screenshare._tcp", domain: nil), using: .tcp)
        b.browseResultsChangedHandler = { [weak self] results, _ in
            DispatchQueue.main.async {
                guard let self = self else { return }
                for r in results {
                    if case let .service(name, _, _, _) = r.endpoint {
                        let clean = name.replacingOccurrences(of: "AGMirror2-", with: "").replacingOccurrences(of: "ScreenShare-", with: "")
                        self.found["bonjour:\(clean)"] = DiscoveredPC(id: "bonjour:\(clean)", name: clean, ip: "", detail: "Bonjour • Wi-Fi/LAN")
                    }
                }
                self.pcs = Array(self.found.values).sorted { $0.name < $1.name }
            }
        }
        b.start(queue: .main)
        browser = b
    }

    private func startBeacon() {
        udpListener?.cancel()
        let udpParams = NWParameters.udp
        udpParams.allowLocalEndpointReuse = true
        guard let port = NWEndpoint.Port(rawValue: SSPorts.udpBeacon),
              let l = try? NWListener(using: udpParams, on: port) else { return }
        l.newConnectionHandler = { [weak self] c in
            c.start(queue: .main)
            c.receiveMessage { [weak self] data, _, _, _ in
                if let self = self, let data = data, let text = String(data: data, encoding: .utf8),
                   text.hasPrefix("SSBEACON1|") {
                    let parts = text.split(separator: "|")
                    let hostName = parts.count >= 3 ? String(parts[2]) : "Windows PC"
                    let pinNote = (parts.count >= 4 && parts[3] == "1") ? " • PIN" : ""
                    var senderIp = ""
                    if case let .hostPort(host, _) = c.endpoint { senderIp = "\(host)" }
                    self.found["udp:\(hostName)"] = DiscoveredPC(
                        id: "udp:\(hostName)", name: hostName, ip: senderIp, detail: "LAN \(senderIp)\(pinNote)")
                    self.pcs = Array(self.found.values).sorted { $0.name < $1.name }
                }
                c.cancel()
            }
        }
        l.start(queue: .main)
        udpListener = l
    }

    private func startSyncListener() {
        syncListener?.cancel()
        let tcpParams = NWParameters.tcp
        tcpParams.allowLocalEndpointReuse = true
        guard let port = NWEndpoint.Port(rawValue: SSPorts.iosSyncTcp),
              let l = try? NWListener(using: tcpParams, on: port) else { return }
        l.newConnectionHandler = { [weak self] c in
            c.start(queue: .global(qos: .utility))
            c.receive(minimumIncompleteLength: 1, maximumLength: 8192) { [weak self] data, _, _, _ in
                if let data = data, let text = String(data: data, encoding: .utf8) {
                    var map = [String: String]()
                    for line in text.split(whereSeparator: { $0 == "\n" || $0 == "\r" }) {
                        if let eq = line.firstIndex(of: "=") {
                            let k = String(line[..<eq])
                            let v = String(line[line.index(after: eq)...])
                            map[k] = v
                        }
                    }
                    if !map.isEmpty {
                        DispatchQueue.main.async { self?.onRemoteSync?(map) }
                    }
                }
                c.cancel()
            }
        }
        l.start(queue: .main)
        syncListener = l
    }

    func pushToPC(manualIp: String, payload: String) {
        var targets = pcs.compactMap { $0.ip.isEmpty ? nil : $0.ip }
        let m = manualIp.trimmingCharacters(in: .whitespaces)
        if !m.isEmpty && !targets.contains(m) { targets.append(m) }
        guard let port = NWEndpoint.Port(rawValue: SSPorts.prefsTcp), let data = payload.data(using: .utf8) else { return }
        for ip in targets {
            let c = NWConnection(host: NWEndpoint.Host(ip), port: port, using: .tcp)
            c.stateUpdateHandler = { st in
                if case .ready = st { c.send(content: data, completion: .contentProcessed { _ in c.cancel() }) }
                else if case .failed = st { c.cancel() }
            }
            c.start(queue: .global(qos: .utility))
        }
    }
}

struct BroadcastPicker: UIViewRepresentable {
    @Binding var trigger: Int
    var showMic: Bool

    func makeUIView(context: Context) -> RPSystemBroadcastPickerView {
        let v = RPSystemBroadcastPickerView(frame: CGRect(x: 0, y: 0, width: 1, height: 1))
        let baseId = Bundle.main.bundleIdentifier ?? "com.filmybro.agmirror2"
        v.preferredExtension = "\(baseId).broadcast"
        v.showsMicrophoneButton = showMic
        v.alpha = 0.01
        return v
    }
    func updateUIView(_ v: RPSystemBroadcastPickerView, context: Context) {
        v.showsMicrophoneButton = showMic
        guard trigger > context.coordinator.last else { return }
        context.coordinator.last = trigger
        for sub in v.subviews { if let b = sub as? UIButton { b.sendActions(for: .touchUpInside) } }
    }
    func makeCoordinator() -> Coordinator { Coordinator() }
    final class Coordinator { var last = 0 }
}

struct ContentView: View {
    @StateObject private var pcBrowser = PCBrowser()
    @State private var trigger = 0
    @State private var showGuide = false
    @State private var suppressPush = false
    @State private var syncBadge = ""

    // ALL toggles mirrored TWO-WAY with Windows AGMirrorReceiver.exe!
    @State private var engine = SharedPrefs.store().object(forKey: SharedPrefs.engineKey) as? Int ?? 0
    @State private var airplay4k = SharedPrefs.store().object(forKey: SharedPrefs.airplay4kKey) as? Bool ?? true
    @State private var airplayBridge = SharedPrefs.store().object(forKey: SharedPrefs.airplayBridgeKey) as? Bool ?? true
    @State private var airplayRunning = false

    @State private var codec = SharedPrefs.store().object(forKey: SharedPrefs.codecKey) as? Int ?? 2
    @State private var maxEdge = SharedPrefs.store().object(forKey: SharedPrefs.maxEdgeKey) as? Int ?? 0
    @State private var fps = SharedPrefs.store().object(forKey: SharedPrefs.fpsKey) as? Int ?? 60
    @State private var latency = SharedPrefs.store().object(forKey: SharedPrefs.latencyKey) as? Int ?? 0
    @State private var bitrate = Double(SharedPrefs.store().object(forKey: SharedPrefs.bitrateKey) as? Int ?? 35)
    @State private var colorMode = SharedPrefs.store().object(forKey: SharedPrefs.colorKey) as? Int ?? 0
    @State private var sharpen = SharedPrefs.store().object(forKey: SharedPrefs.sharpenKey) as? Int ?? 1
    @State private var rotMode = SharedPrefs.store().object(forKey: SharedPrefs.rotModeKey) as? Int ?? 0
    @State private var flipH = SharedPrefs.store().object(forKey: SharedPrefs.flipHKey) as? Bool ?? false
    @State private var bgMode = SharedPrefs.store().object(forKey: SharedPrefs.bgModeKey) as? Int ?? 0
    @State private var bezel = SharedPrefs.store().object(forKey: SharedPrefs.bezelKey) as? Bool ?? false

    @State private var vcam = SharedPrefs.store().object(forKey: SharedPrefs.vcamKey) as? Bool ?? true
    @State private var spout = SharedPrefs.store().object(forKey: SharedPrefs.spoutKey) as? Bool ?? true
    @State private var mjpeg = SharedPrefs.store().object(forKey: SharedPrefs.mjpegKey) as? Bool ?? false
    @State private var obsClean = SharedPrefs.store().object(forKey: SharedPrefs.obsCleanKey) as? Bool ?? false
    @State private var showOverlay = SharedPrefs.store().object(forKey: SharedPrefs.showOverlayKey) as? Bool ?? true
    @State private var burnOverlay = SharedPrefs.store().object(forKey: SharedPrefs.burnOverlayKey) as? Bool ?? false

    @State private var appAudio = SharedPrefs.store().object(forKey: SharedPrefs.appAudioKey) as? Bool ?? true
    @State private var micAudio = SharedPrefs.store().object(forKey: SharedPrefs.micAudioKey) as? Bool ?? false
    @State private var mute = SharedPrefs.store().object(forKey: SharedPrefs.muteKey) as? Bool ?? false
    @State private var audioDelay = Double(SharedPrefs.store().object(forKey: SharedPrefs.audioDelayKey) as? Int ?? 0)
    @State private var manualIp = SharedPrefs.store().string(forKey: SharedPrefs.manualIpKey) ?? ""

    private func saveLocal() {
        let s = SharedPrefs.store()
        s.set(engine, forKey: SharedPrefs.engineKey)
        s.set(airplay4k, forKey: SharedPrefs.airplay4kKey)
        s.set(airplayBridge, forKey: SharedPrefs.airplayBridgeKey)
        s.set(codec, forKey: SharedPrefs.codecKey)
        s.set(maxEdge, forKey: SharedPrefs.maxEdgeKey)
        s.set(fps, forKey: SharedPrefs.fpsKey)
        s.set(latency, forKey: SharedPrefs.latencyKey)
        s.set(Int(bitrate), forKey: SharedPrefs.bitrateKey)
        s.set(colorMode, forKey: SharedPrefs.colorKey)
        s.set(sharpen, forKey: SharedPrefs.sharpenKey)
        s.set(rotMode, forKey: SharedPrefs.rotModeKey)
        s.set(flipH, forKey: SharedPrefs.flipHKey)
        s.set(bgMode, forKey: SharedPrefs.bgModeKey)
        s.set(bezel, forKey: SharedPrefs.bezelKey)
        s.set(vcam, forKey: SharedPrefs.vcamKey)
        s.set(spout, forKey: SharedPrefs.spoutKey)
        s.set(mjpeg, forKey: SharedPrefs.mjpegKey)
        s.set(obsClean, forKey: SharedPrefs.obsCleanKey)
        s.set(showOverlay, forKey: SharedPrefs.showOverlayKey)
        s.set(burnOverlay, forKey: SharedPrefs.burnOverlayKey)
        s.set(appAudio, forKey: SharedPrefs.appAudioKey)
        s.set(micAudio, forKey: SharedPrefs.micAudioKey)
        s.set(mute, forKey: SharedPrefs.muteKey)
        s.set(Int(audioDelay), forKey: SharedPrefs.audioDelayKey)
        s.set(manualIp, forKey: SharedPrefs.manualIpKey)
    }

    private func pushPrefs(extra: String = "") {
        guard !suppressPush else { return }
        saveLocal()
        let payload = """
        engine=\(engine)
        airplay4k=\(airplay4k ? 1 : 0)
        airplayBridge=\(airplayBridge ? 1 : 0)
        codec=\(codec)
        maxEdge=\(maxEdge)
        fps=\(fps)
        latency=\(latency)
        bitrate=\(Int(bitrate))
        color=\(colorMode)
        sharpen=\(sharpen)
        rotMode=\(rotMode)
        flipH=\(flipH ? 1 : 0)
        bgMode=\(bgMode)
        bezel=\(bezel ? 1 : 0)
        vcam=\(vcam ? 1 : 0)
        spout=\(spout ? 1 : 0)
        mjpeg=\(mjpeg ? 1 : 0)
        obsClean=\(obsClean ? 1 : 0)
        showOverlay=\(showOverlay ? 1 : 0)
        burnOverlay=\(burnOverlay ? 1 : 0)
        appAudio=\(appAudio ? 1 : 0)
        micAudio=\(micAudio ? 1 : 0)
        mute=\(mute ? 1 : 0)
        audioDelay=\(Int(audioDelay))
        \(extra)
        """
        pcBrowser.pushToPC(manualIp: manualIp, payload: payload)
        syncBadge = "Synced"
    }

    private func applyRemote(_ m: [String: String]) {
        suppressPush = true
        if let v = m["engine"], let i = Int(v) { engine = i }
        if let v = m["airplay4k"] { airplay4k = (v != "0") }
        if let v = m["airplayBridge"] { airplayBridge = (v != "0") }
        if let v = m["airplayRunning"] { airplayRunning = (v != "0") }
        if let v = m["codec"], let i = Int(v) { codec = i }
        if let v = m["maxEdge"], let i = Int(v) { maxEdge = i }
        if let v = m["fps"], let i = Int(v) { fps = i }
        if let v = m["latency"], let i = Int(v) { latency = i }
        if let v = m["bitrate"], let i = Int(v) { bitrate = Double(i) }
        if let v = m["color"], let i = Int(v) { colorMode = i }
        if let v = m["sharpen"], let i = Int(v) { sharpen = i }
        if let v = m["rotMode"], let i = Int(v) { rotMode = i }
        if let v = m["flipH"] { flipH = (v != "0") }
        if let v = m["bgMode"], let i = Int(v) { bgMode = i }
        if let v = m["bezel"] { bezel = (v != "0") }
        if let v = m["vcam"] { vcam = (v != "0") }
        if let v = m["spout"] { spout = (v != "0") }
        if let v = m["mjpeg"] { mjpeg = (v != "0") }
        if let v = m["obsClean"] { obsClean = (v != "0") }
        if let v = m["showOverlay"] { showOverlay = (v != "0") }
        if let v = m["burnOverlay"] { burnOverlay = (v != "0") }
        if let v = m["appAudio"] { appAudio = (v != "0") }
        if let v = m["micAudio"] { micAudio = (v != "0") }
        if let v = m["mute"] { mute = (v != "0") }
        if let v = m["audioDelay"], let i = Int(v) { audioDelay = Double(i) }
        saveLocal()
        syncBadge = "Updated from PC"
        suppressPush = false
    }

    var body: some View {
        NavigationView {
            ScrollView {
                VStack(spacing: 14) {
                    // Header
                    VStack(spacing: 6) {
                        ZStack {
                            RoundedRectangle(cornerRadius: 18)
                                .fill(LinearGradient(colors: [.cyan, .blue, .purple], startPoint: .topLeading, endPoint: .bottomTrailing))
                                .frame(width: 60, height: 60)
                            Image(systemName: "rectangle.on.rectangle.angled")
                                .font(.system(size: 26, weight: .semibold)).foregroundColor(.white)
                        }
                        Text("AG Mirror 2").font(.title2.bold())
                        Text("4K AirPlay 2 + USB-C Mirroring • Two-Way PC Sync").font(.caption).foregroundColor(.secondary)
                    }

                    // Primary Start Button (Engine 1)
                    Button { pushPrefs(); trigger += 1 } label: {
                        HStack {
                            Image(systemName: "play.circle.fill").font(.title2)
                            Text("Start App Mirroring (USB-C / Wi-Fi)").font(.headline)
                        }.frame(maxWidth: .infinity).padding(.vertical, 6)
                    }.buttonStyle(.borderedProminent).controlSize(.large).tint(.blue)

                    // Engine 2: AirPlay 2 4K HEVC Remote Controls
                    GroupBox {
                        VStack(alignment: .leading, spacing: 10) {
                            Toggle("AirPlay 2 4K HEVC Mode", isOn: $airplay4k).onChange(of: airplay4k) { _ in pushPrefs() }
                            Toggle("Pipe 4K AirPlay into Virtual Cam / Spout2", isOn: $airplayBridge).onChange(of: airplayBridge) { _ in pushPrefs() }
                            HStack(spacing: 10) {
                                Button {
                                    engine = 1
                                    pushPrefs(extra: "airplayCmd=1")
                                } label: {
                                    Label(airplayRunning ? "Restart 4K AirPlay" : "Start 4K AirPlay on PC", systemImage: "airplayvideo")
                                        .frame(maxWidth: .infinity)
                                }.buttonStyle(.borderedProminent).tint(.purple)
                                Button {
                                    engine = 0
                                    pushPrefs(extra: "airplayCmd=0")
                                } label: {
                                    Text("Stop")
                                }.buttonStyle(.bordered)
                            }
                            Text("After starting, swipe Control Center -> Screen Mirroring -> AG-Mirror-PC.")
                                .font(.caption2).foregroundColor(.secondary)
                        }
                    } label: {
                        Label("AirPlay 2 (4K HEVC — Best Quality!)", systemImage: "sparkles.tv")
                    }

                    // OBS Virtual Camera & Stats Overlay Toggles
                    GroupBox {
                        VStack(alignment: .leading, spacing: 10) {
                            Toggle("AG Mirror Virtual Camera (up to 4K)", isOn: $vcam).onChange(of: vcam) { _ in pushPrefs() }
                            Toggle("Spout2 GPU Output ('AG Mirror 2')", isOn: $spout).onChange(of: spout) { _ in pushPrefs() }
                            Toggle("HTTP MJPEG Stream (:5008)", isOn: $mjpeg).onChange(of: mjpeg) { _ in pushPrefs() }
                            Toggle("OBS Clean Mode (hide title/HUD)", isOn: $obsClean).onChange(of: obsClean) { _ in pushPrefs() }
                            Divider()
                            Toggle("Stats Overlay HUD (FPS/Latency/Res)", isOn: $showOverlay).onChange(of: showOverlay) { _ in pushPrefs() }
                            Toggle("Burn Overlay into Virtual Cam / OBS", isOn: $burnOverlay).onChange(of: burnOverlay) { _ in pushPrefs() }
                        }
                    } label: {
                        HStack {
                            Label("OBS & Overlay (Two-Way)", systemImage: "video.badge.checkmark")
                            Spacer()
                            if !syncBadge.isEmpty { Text(syncBadge).font(.caption2).foregroundColor(.green) }
                        }
                    }

                    // Encoding / Latency / FPS / Rotation
                    GroupBox {
                        VStack(alignment: .leading, spacing: 10) {
                            HStack {
                                Text("Resolution").font(.subheadline); Spacer()
                                Picker("", selection: $maxEdge) {
                                    Text("Max").tag(0); Text("1440p").tag(2560); Text("1080p").tag(1920); Text("720p").tag(1280)
                                }.pickerStyle(.segmented).frame(maxWidth: 225).onChange(of: maxEdge) { _ in pushPrefs() }
                            }
                            HStack {
                                Text("FPS").font(.subheadline); Spacer()
                                Picker("", selection: $fps) {
                                    Text("30").tag(30); Text("60").tag(60); Text("120 Exp").tag(120)
                                }.pickerStyle(.segmented).frame(maxWidth: 210).onChange(of: fps) { _ in pushPrefs() }
                            }
                            HStack {
                                Text("Latency").font(.subheadline); Spacer()
                                Picker("", selection: $latency) {
                                    Text("Ultra-Low").tag(0); Text("Balanced").tag(1); Text("Smooth").tag(2)
                                }.pickerStyle(.segmented).frame(maxWidth: 225).onChange(of: latency) { _ in pushPrefs() }
                            }
                            VStack(alignment: .leading, spacing: 2) {
                                HStack { Text("Bitrate").font(.subheadline); Spacer(); Text("\(Int(bitrate)) Mbps").font(.subheadline.monospacedDigit()).foregroundColor(.blue) }
                                Slider(value: $bitrate, in: 5...100, step: 5) { editing in if !editing { pushPrefs() } }
                            }
                            HStack {
                                Text("Codec").font(.subheadline); Spacer()
                                Picker("", selection: $codec) { Text("HEVC").tag(2); Text("H.264").tag(1) }
                                    .pickerStyle(.segmented).frame(maxWidth: 160).onChange(of: codec) { _ in pushPrefs() }
                            }
                            HStack {
                                Text("Color").font(.subheadline); Spacer()
                                Picker("", selection: $colorMode) { Text("Auto").tag(0); Text("Full").tag(1); Text("Limited").tag(2) }
                                    .pickerStyle(.segmented).frame(maxWidth: 205).onChange(of: colorMode) { _ in pushPrefs() }
                            }
                            HStack {
                                Text("Sharpen").font(.subheadline); Spacer()
                                Picker("", selection: $sharpen) { Text("Off").tag(0); Text("Subtle").tag(1); Text("Crisp").tag(2) }
                                    .pickerStyle(.segmented).frame(maxWidth: 205).onChange(of: sharpen) { _ in pushPrefs() }
                            }
                            HStack {
                                Text("Rotation Fix").font(.subheadline); Spacer()
                                Picker("", selection: $rotMode) {
                                    Text("Auto (Fixed)").tag(0); Text("Flip Land 180°").tag(1)
                                    Text("0°").tag(2); Text("90°").tag(3); Text("180°").tag(4); Text("270°").tag(5)
                                }.pickerStyle(.menu).onChange(of: rotMode) { _ in pushPrefs() }
                            }
                            HStack {
                                Text("Background").font(.subheadline); Spacer()
                                Picker("", selection: $bgMode) {
                                    Text("Dark").tag(0); Text("Black").tag(1); Text("Chroma Green").tag(2); Text("Magenta").tag(3)
                                }.pickerStyle(.menu).onChange(of: bgMode) { _ in pushPrefs() }
                            }
                            Toggle("Mirror Horizontal", isOn: $flipH).onChange(of: flipH) { _ in pushPrefs() }
                            Toggle("Rounded Phone Bezel", isOn: $bezel).onChange(of: bezel) { _ in pushPrefs() }
                        }
                    } label: { Label("Quality, Latency & Picture", systemImage: "slider.horizontal.3") }

                    // Audio
                    GroupBox {
                        VStack(alignment: .leading, spacing: 10) {
                            Toggle("App / Game Audio", isOn: $appAudio).onChange(of: appAudio) { _ in pushPrefs() }
                            Toggle("iPhone Microphone", isOn: $micAudio).onChange(of: micAudio) { _ in pushPrefs() }
                            Toggle("Mute PC Audio", isOn: $mute).onChange(of: mute) { _ in pushPrefs() }
                            VStack(alignment: .leading, spacing: 2) {
                                HStack { Text("Audio Sync Delay").font(.subheadline); Spacer(); Text("\(Int(audioDelay)) ms").font(.subheadline.monospacedDigit()) }
                                Slider(value: $audioDelay, in: 0...250, step: 5) { editing in if !editing { pushPrefs() } }
                            }
                        }
                    } label: { Label("Audio & Lip-Sync", systemImage: "speaker.wave.2") }

                    // PC Discovery
                    GroupBox {
                        VStack(alignment: .leading, spacing: 8) {
                            if pcBrowser.pcs.isEmpty {
                                HStack { ProgressView(); Text("Searching for AG Mirror 2 on PC…").font(.caption).foregroundColor(.secondary) }
                            } else {
                                ForEach(pcBrowser.pcs) { pc in
                                    HStack {
                                        Image(systemName: "desktopcomputer").foregroundColor(.blue)
                                        VStack(alignment: .leading) {
                                            Text(pc.name).font(.subheadline.bold())
                                            Text(pc.detail).font(.caption2).foregroundColor(.secondary)
                                        }
                                        Spacer()
                                        Image(systemName: "checkmark.circle.fill").foregroundColor(.green)
                                    }
                                }
                            }
                            TextField("Manual PC IP (e.g. 192.168.1.42)", text: $manualIp)
                                .textFieldStyle(.roundedBorder).keyboardType(.numbersAndPunctuation).autocapitalization(.none)
                            Button("Sync All Toggles Now") { pushPrefs() }.font(.caption.bold())
                        }
                    } label: { Label("Windows PC Connection", systemImage: "cable.connector") }

                    Button { showGuide = true } label: {
                        Label("iPhone 17 Pro Max Limits & OBS Setup", systemImage: "info.circle").font(.footnote)
                    }.padding(.bottom, 8)

                    BroadcastPicker(trigger: $trigger, showMic: micAudio).frame(width: 1, height: 1)
                }.padding()
            }
            .navigationBarHidden(true)
            .sheet(isPresented: $showGuide) {
                NavigationView {
                    List {
                        Section("4K & 120 fps on iPhone 17 Pro Max") {
                            Text("AirPlay 2 (UxPlay -h265 -s 3840x2160) is the ONLY PC mirroring method Apple allows up to 4K HDR class.")
                            Text("ReplayKit Broadcast Extensions are capped by Apple's replayd at ~1920px & 50 MB RAM.")
                            Text("Apple caps ALL iPhones at 60 fps max across ReplayKit, AirPlay 2, AND USB-C HDMI.")
                        }
                        Section("OBS Studio") {
                            Text("Run register-vcam.bat as Admin once, restart OBS, and add Video Capture Device -> 'AG Mirror Virtual Camera' (up to 4K!).")
                            Text("Keep 'Burn Overlay into Virtual Cam' OFF for clean stream video, or ON to show live FPS/latency inside OBS.")
                        }
                    }
                    .navigationTitle("AG Mirror 2 Guide")
                    .toolbar { Button("Done") { showGuide = false } }
                }
            }
        }
        .navigationViewStyle(.stack)
        .onAppear {
            pcBrowser.onRemoteSync = { map in applyRemote(map) }
            pcBrowser.start()
        }
    }
}
