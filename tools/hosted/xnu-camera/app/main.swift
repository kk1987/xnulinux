// SPDX-License-Identifier: MIT
//
// XnuCamera.app installs (or, with "deactivate", removes) the camera extension it carries. macOS installs a system
// extension only for an app in /Applications, and asks the user to allow it in System Settings > General > Login Items
// & Extensions the first time. Run it with `open /Applications/XnuCamera.app [--args deactivate]`; it logs to
// ~/Library/Logs/XnuCamera.log and quits.

import Foundation
import SystemExtensions

let extensionID = Bundle.main.bundleIdentifier! + ".extension"
let logURL = FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent("Library/Logs/XnuCamera.log")

func say(_ s: String) {
    let line = "\(Date()) \(s)\n"
    FileHandle.standardError.write(line.data(using: .utf8)!)
    if let h = try? FileHandle(forWritingTo: logURL) {
        h.seekToEndOfFile()
        h.write(line.data(using: .utf8)!)
        try? h.close()
    } else {
        try? line.data(using: .utf8)!.write(to: logURL)
    }
}

final class Delegate: NSObject, OSSystemExtensionRequestDelegate {
    func request(_ request: OSSystemExtensionRequest,
                 actionForReplacingExtension existing: OSSystemExtensionProperties,
                 withExtension ext: OSSystemExtensionProperties) -> OSSystemExtensionRequest.ReplacementAction {
        say("replacing \(existing.bundleShortVersion) (\(existing.bundleVersion)) with \(ext.bundleShortVersion) (\(ext.bundleVersion))")
        return .replace
    }

    func requestNeedsUserApproval(_ request: OSSystemExtensionRequest) {
        say("needs approval: System Settings > General > Login Items & Extensions > Camera Extensions")
    }

    func request(_ request: OSSystemExtensionRequest, didFinishWithResult result: OSSystemExtensionRequest.Result) {
        say("done: \(result == .completed ? "completed" : "will complete after a restart")")
        exit(0)
    }

    func request(_ request: OSSystemExtensionRequest, didFailWithError error: Error) {
        let e = error as NSError
        say("failed: \(e.domain) \(e.code): \(e.localizedDescription)")
        exit(1)
    }
}

let deactivate = CommandLine.arguments.contains("deactivate")
let delegate = Delegate()
let req = deactivate
    ? OSSystemExtensionRequest.deactivationRequest(forExtensionWithIdentifier: extensionID, queue: .main)
    : OSSystemExtensionRequest.activationRequest(forExtensionWithIdentifier: extensionID, queue: .main)
req.delegate = delegate
say("\(deactivate ? "deactivating" : "activating") \(extensionID)")
OSSystemExtensionManager.shared.submitRequest(req)
// Waiting for approval can take as long as the user does.
dispatchMain()
