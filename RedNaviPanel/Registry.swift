// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

import Foundation
import IOKit

enum Registry {
    private static func property(_ entry: io_registry_entry_t, _ key: String) -> Any? {
        IORegistryEntryCreateCFProperty(entry, key as CFString, nil, 0)?.takeRetainedValue()
    }

    private static func identifier(_ entry: io_registry_entry_t) -> UInt64? {
        var value: UInt64 = 0
        return IORegistryEntryGetRegistryEntryID(entry, &value) == KERN_SUCCESS ? value : nil
    }

    private static func amdDevice(_ service: io_service_t) -> Int? {
        var parent: io_registry_entry_t = 0
        guard IORegistryEntryGetParentEntry(service, kIOServicePlane, &parent) == KERN_SUCCESS else { return nil }
        defer { IOObjectRelease(parent) }
        func pci(_ key: String) -> Int? {
            guard let data = property(parent, key) as? Data, data.count >= 2 else { return nil }
            return Int(data[0]) | (Int(data[1]) << 8)
        }
        return pci("vendor-id") == 0x1002 ? pci("device-id") : nil
    }

    // Usage submitters attach as children without registering as services.
    private static func clients(_ service: io_service_t) -> [GPUClient] {
        var children: io_iterator_t = 0
        guard IORegistryEntryGetChildIterator(service, kIOServicePlane, &children) == KERN_SUCCESS else { return [] }
        defer { IOObjectRelease(children) }
        var result: [GPUClient] = []
        while case let child = IOIteratorNext(children), child != 0 {
            defer { IOObjectRelease(child) }
            var fields: Unmanaged<CFMutableDictionary>?
            guard IOObjectConformsTo(child, "RedNaviUsageSubmitter") != 0,
                  let id = identifier(child),
                  IORegistryEntryCreateCFProperties(child, &fields, nil, 0) == KERN_SUCCESS,
                  let dictionary = fields?.takeRetainedValue() as? [String: Any],
                  let client = GPUClient(id: id, fields: dictionary) else { continue }
            result.append(client)
        }
        return result.sorted { ($0.memory ?? 0) > ($1.memory ?? 0) }
    }

    static func read(includeClients: Bool) -> [GPU] {
        var services: io_iterator_t = 0
        guard IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("RedNaviAccel2"),
                                           &services) == KERN_SUCCESS else { return [] }
        defer { IOObjectRelease(services) }
        var result: [GPU] = []
        while case let service = IOIteratorNext(services), service != 0 {
            defer { IOObjectRelease(service) }
            guard let id = identifier(service) else { continue }
            let stats = property(service, "PerformanceStatistics") as? [String: Any] ?? [:]
            var gpu = GPU(id: id, device: amdDevice(service), gate: property(service, "RedNaviMetalGate"),
                          stats: stats)
            if includeClients { gpu.clients = clients(service) }
            result.append(gpu)
        }
        return result.sorted { ($0.device != 0x7480 ? 1 : 0, $0.id) < ($1.device != 0x7480 ? 1 : 0, $1.id) }
    }
}
