// SPDX-License-Identifier: MIT
//
// XnuCamera's camera extension: one camera, "xnulinux Camera", whose frames come from the Linux host's camera through
// xnu-camera-source (192.168.77.1:47133). The host's camera is on only while an app here streams from this one. Until
// the host answers (or when it can't), the stream shows color bars, so an app never waits on a black screen.

import CoreMediaIO
import CoreVideo
import Foundation
import ImageIO
import IOKit.audio
import Network
import os.log

let log = Logger(subsystem: "org.xnulinux.camera", category: "extension")
let hostAddress = NWEndpoint.Host("192.168.77.1")
let hostPort = NWEndpoint.Port(rawValue: 47133)!
let frameRate: Int32 = 30
// sRGB, not device RGB: device RGB looks up a display, which an extension doesn't have (SkyLight logged "Invalid
// display" for every frame), and JPEG frames are sRGB already, so drawing them needs no color conversion.
let srgb = CGColorSpace(name: CGColorSpace.sRGB)!
let sizes: [(Int32, Int32)] = [(1280, 720), (1920, 1080), (640, 480)]

func hostTimeNs() -> UInt64 {
    UInt64(CMClockGetTime(CMClockGetHostTimeClock()).seconds * 1e9)
}

final class StreamSource: NSObject, CMIOExtensionStreamSource {
    private(set) var stream: CMIOExtensionStream!
    let formats: [CMIOExtensionStreamFormat]
    private var activeIndex = 0
    private let queue = DispatchQueue(label: "org.xnulinux.camera.stream")
    private var pool: CVPixelBufferPool?
    private var poolSize = (Int32(0), Int32(0))
    private var formatDesc: CMFormatDescription?
    private var conn: NWConnection?
    private var barsTimer: DispatchSourceTimer?
    private var streaming = false
    private var generation = 0
    private var lastHostFrame: UInt64 = 0
    // Counters for the 5 s statistics line.
    private var nRecv = 0, nDecoded = 0, nBars = 0, nSent = 0, nSendFail = 0, decodeNs: UInt64 = 0
    private var statsSince: UInt64 = 0

    init(localizedName: String, streamID: UUID) {
        var fmts: [CMIOExtensionStreamFormat] = []
        for (w, h) in sizes {
            var fd: CMFormatDescription?
            CMVideoFormatDescriptionCreate(allocator: kCFAllocatorDefault, codecType: kCVPixelFormatType_32BGRA,
                                           width: w, height: h, extensions: nil, formatDescriptionOut: &fd)
            let d = CMTime(value: 1, timescale: frameRate)
            fmts.append(CMIOExtensionStreamFormat(formatDescription: fd!, maxFrameDuration: d, minFrameDuration: d,
                                                  validFrameDurations: nil))
        }
        formats = fmts
        super.init()
        stream = CMIOExtensionStream(localizedName: localizedName, streamID: streamID, direction: .source,
                                     clockType: .hostTime, source: self)
    }

    var availableProperties: Set<CMIOExtensionProperty> { [.streamActiveFormatIndex, .streamFrameDuration] }

    func streamProperties(forProperties properties: Set<CMIOExtensionProperty>) throws -> CMIOExtensionStreamProperties {
        let p = CMIOExtensionStreamProperties(dictionary: [:])
        if properties.contains(.streamActiveFormatIndex) { p.activeFormatIndex = activeIndex }
        if properties.contains(.streamFrameDuration) { p.frameDuration = CMTime(value: 1, timescale: frameRate) }
        return p
    }

    func setStreamProperties(_ p: CMIOExtensionStreamProperties) throws {
        if let i = p.activeFormatIndex, i >= 0, i < formats.count {
            queue.sync {
                activeIndex = i
                if streaming { restart() }
            }
        }
    }

    func authorizedToStartStream(for client: CMIOExtensionClient) -> Bool { true }

    func startStream() throws {
        queue.sync {
            streaming = true
            restart()
        }
    }

    func stopStream() throws {
        queue.sync {
            streaming = false
            teardown()
        }
    }

    // MARK: on the queue

    private var size: (Int32, Int32) { sizes[activeIndex] }

    private func teardown() {
        generation += 1
        conn?.cancel()
        conn = nil
        barsTimer?.cancel()
        barsTimer = nil
    }

    private func restart() {
        teardown()
        let gen = generation
        let (w, h) = size
        log.info("stream \(w)x\(h): connecting to the host")
        startBars(gen)
        let c = NWConnection(host: hostAddress, port: hostPort, using: .tcp)
        conn = c
        c.stateUpdateHandler = { [weak self] st in
            guard let self else { return }
            switch st {
            case .ready:
                var req = Data("XCQ1".utf8)
                for v in [UInt16(w), UInt16(h), UInt16(frameRate)] { withUnsafeBytes(of: v.bigEndian) { req.append(contentsOf: $0) } }
                c.send(content: req, completion: .contentProcessed { _ in })
                self.readHeader(c, gen)
            case .failed(let e), .waiting(let e):
                log.error("host camera: \(e.localizedDescription, privacy: .public)")
                self.retry(gen)
            default:
                break
            }
        }
        c.start(queue: queue)
    }

    private func retry(_ gen: Int) {
        guard gen == generation, streaming else { return }
        conn?.cancel()
        conn = nil
        queue.asyncAfter(deadline: .now() + 2) { [weak self] in
            guard let self, gen == self.generation, self.streaming else { return }
            self.restart()
        }
    }

    private func readHeader(_ c: NWConnection, _ gen: Int) {
        c.receive(minimumIncompleteLength: 8, maximumLength: 8) { [weak self] data, _, _, err in
            guard let self, gen == self.generation else { return }
            guard let d = data, d.count == 8, d.prefix(4) == Data("XCH1".utf8) else {
                log.error("host camera: no stream (\(err?.localizedDescription ?? "closed", privacy: .public))")
                return self.retry(gen)
            }
            let hw = Int(d[4]) << 8 | Int(d[5]), hh = Int(d[6]) << 8 | Int(d[7])
            log.info("host camera streams \(hw)x\(hh)")
            self.readFrame(c, gen)
        }
    }

    private func readFrame(_ c: NWConnection, _ gen: Int) {
        c.receive(minimumIncompleteLength: 4, maximumLength: 4) { [weak self] data, _, _, err in
            guard let self, gen == self.generation else { return }
            guard let d = data, d.count == 4 else {
                log.error("host camera: stream ended (\(err?.localizedDescription ?? "closed", privacy: .public))")
                return self.retry(gen)
            }
            let n = Int(d[0]) << 24 | Int(d[1]) << 16 | Int(d[2]) << 8 | Int(d[3])
            guard n > 0, n < 32 << 20 else { return self.retry(gen) }
            c.receive(minimumIncompleteLength: n, maximumLength: n) { [weak self] jpeg, _, _, err in
                guard let self, gen == self.generation else { return }
                guard let jpeg, jpeg.count == n else { return self.retry(gen) }
                self.lastHostFrame = hostTimeNs()
                self.nRecv += 1
                self.sendJPEG(jpeg)
                self.stats()
                self.readFrame(c, gen)
            }
        }
    }

    // Color bars while the host has sent nothing for a second: at the start, and if it stalls.
    private func startBars(_ gen: Int) {
        let t = DispatchSource.makeTimerSource(queue: queue)
        t.schedule(deadline: .now(), repeating: .milliseconds(Int(1000 / frameRate)))
        t.setEventHandler { [weak self] in
            guard let self, gen == self.generation else { return }
            if hostTimeNs() &- self.lastHostFrame > 1_000_000_000 { self.nBars += 1; self.sendBars() }
            self.stats()
        }
        barsTimer = t
        t.resume()
    }

    private func stats() {
        let now = hostTimeNs()
        if statsSince == 0 { statsSince = now }
        guard now &- statsSince >= 5_000_000_000 else { return }
        let s = Double(now &- statsSince) / 1e9
        log.notice("\(self.size.0)x\(self.size.1): recv \(Double(self.nRecv) / s, format: .fixed(precision: 1)) decoded \(Double(self.nDecoded) / s, format: .fixed(precision: 1)) bars \(Double(self.nBars) / s, format: .fixed(precision: 1)) sent \(Double(self.nSent) / s, format: .fixed(precision: 1)) /s, send failures \(self.nSendFail), decode \(self.nDecoded > 0 ? Double(self.decodeNs) / Double(self.nDecoded) / 1e6 : 0, format: .fixed(precision: 1)) ms")
        nRecv = 0; nDecoded = 0; nBars = 0; nSent = 0; nSendFail = 0; decodeNs = 0; statsSince = now
    }

    private func pixelBuffer() -> CVPixelBuffer? {
        let (w, h) = size
        if pool == nil || poolSize != (w, h) {
            let attrs: [CFString: Any] = [
                kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_32BGRA,
                kCVPixelBufferWidthKey: w, kCVPixelBufferHeightKey: h,
                kCVPixelBufferIOSurfacePropertiesKey: [:] as CFDictionary,
            ]
            pool = nil
            CVPixelBufferPoolCreate(kCFAllocatorDefault, nil, attrs as CFDictionary, &pool)
            poolSize = (w, h)
            formatDesc = nil
        }
        var pb: CVPixelBuffer?
        guard let pool, CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb) == kCVReturnSuccess else { return nil }
        return pb
    }

    private func draw(_ body: (CGContext, Int, Int) -> Void) {
        guard let pb = pixelBuffer() else { nSendFail += 1; return }
        CVPixelBufferLockBaseAddress(pb, [])
        let w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb)
        if let ctx = CGContext(data: CVPixelBufferGetBaseAddress(pb), width: w, height: h, bitsPerComponent: 8,
                               bytesPerRow: CVPixelBufferGetBytesPerRow(pb), space: srgb,
                               bitmapInfo: CGImageAlphaInfo.premultipliedFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue) {
            body(ctx, w, h)
        }
        CVPixelBufferUnlockBaseAddress(pb, [])
        send(pb)
    }

    private func sendBars() {
        let colors: [(CGFloat, CGFloat, CGFloat)] = [(0.75, 0.75, 0.75), (0.75, 0.75, 0), (0, 0.75, 0.75), (0, 0.75, 0),
                                                     (0.75, 0, 0.75), (0.75, 0, 0), (0, 0, 0.75)]
        draw { ctx, w, h in
            let bw = CGFloat(w) / CGFloat(colors.count)
            for (i, c) in colors.enumerated() {
                ctx.setFillColor(red: c.0, green: c.1, blue: c.2, alpha: 1)
                ctx.fill(CGRect(x: CGFloat(i) * bw, y: 0, width: bw + 1, height: CGFloat(h)))
            }
        }
    }

    private func sendJPEG(_ jpeg: Data) {
        let t0 = hostTimeNs()
        defer { decodeNs += hostTimeNs() &- t0 }
        guard let src = CGImageSourceCreateWithData(jpeg as CFData, nil),
              let img = CGImageSourceCreateImageAtIndex(src, 0, nil) else { return }
        draw { ctx, w, h in
            ctx.interpolationQuality = .low
            ctx.draw(img, in: CGRect(x: 0, y: 0, width: w, height: h))
        }
        nDecoded += 1
    }

    private func send(_ pb: CVPixelBuffer) {
        if formatDesc == nil {
            CMVideoFormatDescriptionCreateForImageBuffer(allocator: kCFAllocatorDefault, imageBuffer: pb, formatDescriptionOut: &formatDesc)
        }
        guard let formatDesc else { return }
        let now = hostTimeNs()
        var timing = CMSampleTimingInfo(duration: CMTime(value: 1, timescale: frameRate),
                                        presentationTimeStamp: CMTime(value: CMTimeValue(now), timescale: 1_000_000_000),
                                        decodeTimeStamp: .invalid)
        var sb: CMSampleBuffer?
        guard CMSampleBufferCreateForImageBuffer(allocator: kCFAllocatorDefault, imageBuffer: pb, dataReady: true,
                                                 makeDataReadyCallback: nil, refcon: nil, formatDescription: formatDesc,
                                                 sampleTiming: &timing, sampleBufferOut: &sb) == noErr, let sb else { nSendFail += 1; return }
        stream.send(sb, discontinuity: [], hostTimeInNanoseconds: now)
        nSent += 1
    }
}

final class DeviceSource: NSObject, CMIOExtensionDeviceSource {
    private(set) var device: CMIOExtensionDevice!
    private var streamSource: StreamSource!

    init(localizedName: String) {
        super.init()
        device = CMIOExtensionDevice(localizedName: localizedName,
                                     deviceID: UUID(uuidString: "6E1B0C5A-8F2D-4A57-9C1E-2B7D3F40A001")!,
                                     legacyDeviceID: nil, source: self)
        streamSource = StreamSource(localizedName: "\(localizedName).Video",
                                    streamID: UUID(uuidString: "6E1B0C5A-8F2D-4A57-9C1E-2B7D3F40A002")!)
        do { try device.addStream(streamSource.stream) } catch { log.fault("addStream: \(error.localizedDescription, privacy: .public)") }
    }

    var availableProperties: Set<CMIOExtensionProperty> { [.deviceTransportType, .deviceModel] }

    func deviceProperties(forProperties properties: Set<CMIOExtensionProperty>) throws -> CMIOExtensionDeviceProperties {
        let p = CMIOExtensionDeviceProperties(dictionary: [:])
        if properties.contains(.deviceTransportType) { p.transportType = kIOAudioDeviceTransportTypeBuiltIn }
        if properties.contains(.deviceModel) { p.model = "xnulinux Camera" }
        return p
    }

    func setDeviceProperties(_ deviceProperties: CMIOExtensionDeviceProperties) throws {}
}

final class ProviderSource: NSObject, CMIOExtensionProviderSource {
    private(set) var provider: CMIOExtensionProvider!
    private var deviceSource: DeviceSource!

    init(clientQueue: DispatchQueue?) {
        super.init()
        provider = CMIOExtensionProvider(source: self, clientQueue: clientQueue)
        deviceSource = DeviceSource(localizedName: "xnulinux Camera")
        do { try provider.addDevice(deviceSource.device) } catch { log.fault("addDevice: \(error.localizedDescription, privacy: .public)") }
    }

    func connect(to client: CMIOExtensionClient) throws {}
    func disconnect(from client: CMIOExtensionClient) {}

    var availableProperties: Set<CMIOExtensionProperty> { [.providerManufacturer] }

    func providerProperties(forProperties properties: Set<CMIOExtensionProperty>) throws -> CMIOExtensionProviderProperties {
        let p = CMIOExtensionProviderProperties(dictionary: [:])
        if properties.contains(.providerManufacturer) { p.manufacturer = "xnulinux" }
        return p
    }

    func setProviderProperties(_ providerProperties: CMIOExtensionProviderProperties) throws {}
}

let providerSource = ProviderSource(clientQueue: nil)
CMIOExtensionProvider.startService(provider: providerSource.provider)
CFRunLoopRun()
