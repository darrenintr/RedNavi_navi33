// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

import SwiftUI

@main
struct RedNaviPanel: App {
    var body: some Scene {
        Window("RedNavi 控制面板", id: "panel") {
            Panel()
        }
        .defaultSize(width: 960, height: 630)
    }
}
