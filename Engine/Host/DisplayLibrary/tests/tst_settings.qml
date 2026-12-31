// SPDX-License-Identifier: GPL-3.0-only
// QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software qmltestrunner -input tests/tst_settings.qml
import QtQuick
import QtTest
import ".."

Item {
    width: 900
    height: 620

    ReadyLibrary { id: library; anchors.fill: parent }

    ReadyPerformanceGraph {
        id: compactGraph
        dataModel: ({rect: {width: 86, height: 24},
                     label: "1 s · GAME 123,45 · OUT 123,45 ms",
                     lines: [{heights: [.5], positions: [1]}]})
    }

    TestCase {
        name: "SettingsNavigation"
        when: windowShown
        readonly property var tabs: [
            {id: "overview", title: "Generali"},
            {id: "accounts", title: "Account"},
            {id: "storage", title: "Archiviazione"},
            {id: "display", title: "Schermo"},
            {id: "performance", title: "Prestazioni"},
            {id: "hud", title: "HUD"},
            {id: "interface", title: "Interfaccia"},
            {id: "recording", title: "Registrazione"},
            {id: "controllers", title: "Controller"},
            {id: "privacy", title: "Privacy"}
        ]

        function showSection(index) {
            const id = tabs[index].id
            library.libraryModel = {page: index === 0 ? "settings" : "settings-" + id,
                settingsTab: id, settingsTabs: tabs, cards: [], icons: {},
                nativePageCoversContent: true, nativePage: {
                    width: 828, height: 1600, background: "#191919", version: id,
                    elements: [{id: 0, role: "button", title: "Azione",
                        x: 40, y: 1200, width: 90, height: 32, enabled: true, fontSize: 14, value: 0,
                        color: "#ffffff", fill: "#323232", stroke: "transparent", alignment: "left", borderWidth: 0}]
                }}
            library.outbound = []
            library.forceActiveFocus()
        }

        function checkLastAction(name, value) {
            tryVerify(() => library.outbound.some(action => action.name === name && action.value === value))
        }

        function showList(focus) {
            library.libraryModel = {page:"settings-list",settingsTab:"",settingsListFocus:focus || "overview",
                settingsTabs:tabs,cards:[],icons:{},nativePageCoversContent:false}
            library.inputActive = true
            library.inputKind = "Controller"
            library.outbound = []
            library.forceActiveFocus()
        }

        function fromShelf(tab, reduced) {
            library.libraryModel = {page:"library",libraryTab:tab,libraryItems:[],cards:[],icons:{},reduceMotion:true}
            library.inputActive = true
            library.forceActiveFocus()
            library.outbound = []
            library.libraryModel = {page:"settings-list",settingsTab:"",settingsListFocus:"overview",
                settingsTabs:tabs,cards:[],icons:{},nativePageCoversContent:false,libraryTab:tab,reduceMotion:reduced}
        }

        function test_titlesCrossAndRowsDescendWhileToolsStayFixed() {
            const captions = findChild(library,"readyLibraryCaptions")
            const title = findChild(library,"settingsTitle")
            const header = findChild(library,"readySettingsHeader")
            const list = findChild(library,"readySettingsList")
            const wifi = findChild(library,"toolbar.wifi")
            const position = wifi.mapToItem(library,0,0)
            fromShelf("browse",false)
            verify(library.changingSettings && !captions.enabled)
            verify(findChild(library,"nav.browse").selected)
            verify(wifi.visible && wifi.enabled)
            compare(wifi.mapToItem(library,0,0),position)
            mouseClick(wifi)
            checkLastAction("wifi-controls","")
            tryVerify(() => library.settingsProgress > 0 && library.settingsProgress < 0.8, 400)
            // Sample the overlap independently of the test runner's frame cadence.
            library.settingsProgress = 0.36
            verify(title.opacity > 0 && title.opacity < 1)
            verify(captions.opacity > 0 && captions.opacity < 1)
            verify(title.layer.enabled && captions.layer.enabled)
            verify(list.y < header.detailY && list.y > header.detailY-18)
            verify(findChild(header,"settings.category.overview").opacity >
                   findChild(header,"settings.category.privacy").opacity)
            const phase = library.settingsProgress
            library.libraryModel = Object.assign({}, library.libraryModel, {unread:4})
            compare(library.settingsProgress,phase)
            tryVerify(() => !library.changingSettings)
            compare(library.settingsProgress,1)
            compare(list.y,header.detailY)
            compare(title.opacity,1)
            verify(!captions.visible && !captions.layer.enabled && !title.layer.enabled)
            compare(wifi.mapToItem(library,0,0),position)
            verify(!findChild(library,"readyHome").visible)
        }

        function test_settingsBackAndCaptionMoveAndBlurTogetherIncludingOnExit() {
            fromShelf("home",false)
            const title = findChild(library,"settingsTitle")
            const arrow = findChild(library,"settingsBack")
            const shade = findChild(library,"sectionShade")
            verify(shade.visible)
            compare(shade.color,"#8a000000")
            const list = findChild(library,"readySettingsList")
            const wifi = findChild(library,"toolbar.wifi")
            const origin = wifi.mapToItem(library,0,0)
            function paired() {
                verify(title.opacity > 0 && title.opacity < 1)
                compare(arrow.opacity,title.opacity)
                verify(title.layer.enabled && arrow.layer.enabled)
                fuzzyCompare(title.mapToItem(library,0,title.height/2).y,arrow.mapToItem(library,0,arrow.height/2).y,0.01)
                compare(wifi.mapToItem(library,0,0),origin)
            }
            library.settingsProgress = 0.5
            paired()
            tryVerify(() => !library.changingSettings)
            verify(!arrow.layer.enabled && !title.layer.enabled)
            compare(shade.opacity,1)
            library.libraryModel = {page:"library",libraryItems:[],cards:[],icons:{}}
            verify(library.changingSettings && list.visible && !list.enabled)
            compare(shade.opacity,1)
            compare(title.opacity,1)
            library.settingsProgress = 0.55
            paired()
            tryVerify(() => !library.changingSettings)
            verify(shade.visible && !list.visible && !title.layer.enabled && !arrow.layer.enabled)
            verify(!library.settingsModel && !library.socialModel)
        }

        function test_shaderTintIsIndependentOfThePageAndTheHeaderCurve() {
            fromShelf("home",true)
            const shade = findChild(library,"sectionShade")
            const home = findChild(library,"readyHome")
            const title = findChild(library,"settingsTitle")
            const back = findChild(library,"settingsBack")
            const captions = findChild(library,"readyLibraryCaptions")
            let previous = 0
            for (let frame = 0; frame <= 20; ++frame) {
                library.settingsProgress = Math.min(1,frame * 1000 / (60 * 320))
                verify(shade.visible)
                compare(shade.color,"#8a000000")
                compare(shade.opacity,1)
                compare(home.artOpacity,0)
                compare(back.opacity,title.opacity)
                verify(title.opacity >= previous && title.opacity - previous < 0.1)
                verify(title.opacity + captions.opacity <= 1.0001)
                previous = title.opacity
            }
            compare(previous,1)
            library.libraryModel = {page:"library",libraryItems:[],cards:[],icons:{},reduceMotion:true}
            verify(shade === findChild(library,"sectionShade") && shade.visible)
            compare(home.artOpacity,0)
            library.libraryModel = {page:"session",libraryItems:[],cards:[],icons:{},reduceMotion:true}
            verify(!shade.visible)
        }

        function test_immediateBackAndReducedMotion() {
            fromShelf("home",false)
            tryVerify(() => library.settingsProgress > 0.12 && library.settingsProgress < 0.8,400)
            const phase = library.settingsProgress
            library.libraryModel = {page:"library",libraryTab:"home",libraryItems:[],cards:[],icons:{}}
            fuzzyCompare(library.settingsProgress,phase,0.01)
            tryVerify(() => library.settingsProgress === 0 && !library.changingSettings)
            verify(findChild(library,"nav.library").enabled)
            fromShelf("home",true)
            verify(!library.changingSettings)
            compare(library.settingsProgress,1)
            verify(!findChild(library,"nav.library").visible)
            verify(findChild(library,"settingsBack").visible)
            compare(findChild(library,"settingsTitle").opacity,1)
        }

        function test_rightControlsAreNavigableFromBackAndReturnToTheList() {
            fromShelf("home",true)
            const header = findChild(library,"readySettingsHeader")
            const back = findChild(library,"settingsBack")
            compare(back.width,44)
            compare(back.height,44)
            keyClick(Qt.Key_Up)
            compare(header.focusIndex,0)
            for (const id of ["toolbar.record","nav.settings","toolbar.audio","toolbar.bluetooth","toolbar.wifi"]) {
                keyClick(Qt.Key_Right)
                compare(library.keyboardFocus,id)
                verify(findChild(library,id).enabled)
                compare(header.focusIndex,-1)
            }
            keyClick(Qt.Key_Return)
            checkLastAction("wifi-controls","focus")
            const previous = library.libraryModel
            library.libraryModel = Object.assign({},previous,{controls:{token:"fixture",width:404,height:200,right:410,top:60}})
            compare(library.keyboardFocus,"toolbar.wifi")
            library.libraryModel = previous
            compare(library.keyboardFocus,"toolbar.wifi")
            keyClick(Qt.Key_Left)
            keyClick(Qt.Key_Return)
            checkLastAction("bluetooth-controls","focus")
            keyClick(Qt.Key_Left)
            keyClick(Qt.Key_Return)
            checkLastAction("audio-controls","focus")
            keyClick(Qt.Key_Down)
            compare(library.keyboardFocus,"")
            compare(header.focusIndex,1)
            verify(!library.outbound.some(command => command.name === "settings-tab" || command.name === "hub-tab"))
            showSection(3)
            for (const id of ["nav.settings","toolbar.audio","toolbar.wifi"]) {
                const button = findChild(library,id)
                mouseClick(button)
                checkLastAction(button.actionID === "nav.settings"
                        ? "settings" : button.actionID === "toolbar.audio" ? "audio-controls" : "wifi-controls","")
            }
        }

        function test_settingsTitleFitsEvenWithPlayback() {
            fromShelf("home",true)
            const title = findChild(library,"settingsTitle")
            const back = findChild(library,"settingsBack")
            const top = findChild(library,"readySettingsList")
            const initialWidth = library.parent.width
            library.libraryModel = Object.assign({},library.libraryModel,{playback:{service:"web-music",title:"Test"}})
            try {
                for (const w of [400,560,590,790,900,1240,1920]) {
                    library.parent.width = w
                    verify(!title.truncated && title.width > 0)
                    verify(back.x + back.width < title.x)
                    for (const name of ["toolbar.record","toolbar.wifi","readyWebPlayback"]) {
                        const item = findChild(library,name)
                        if (item.visible) {
                            verify(title.x+title.width <= item.x || title.y+title.height <= item.y+1)
                            verify(item.y+item.height <= top.y)
                        }
                    }
                }
            } finally { library.parent.width = initialWidth }
        }

        function test_verticalFocusFollowsInputWithoutOpeningAnItem() {
            showList()
            const sidebar = findChild(library, "readySettingsHeader")
            const layer = findChild(library, "settingsListFocus")
            const line = findChild(layer, "listFocusBar")
            const wash = findChild(layer, "listFocusWash")
            const row = findChild(library,"settings.category.display")
            const h = sidebar.rowStep
            keyClick(Qt.Key_Down)
            tryVerify(() => layer.active && !layer.moving)
            mouseMove(row)
            tryCompare(layer, "index", 3)
            tryVerify(() => layer.moving && wash.width > 0 && wash.width < row.width * 0.67)
            compare(line.x,0)
            compare(wash.x - line.x - line.width,4)
            compare(row.border.width,0)
            const displayed = line.y
            const width = wash.width
            verify(displayed > 0 && displayed < 3*h + row.height)
            verify(width < row.width)
            tryCompare(layer, "moving",false)
            fuzzyCompare(line.y + line.height / 2, row.y + row.height / 2, 0.5)
            verify(wash.width <= row.width * 0.68 + 1)
            verify(!findChild(library,"settingsListSelection").active)
            keyClick(Qt.Key_Down)
            compare(layer.index, sidebar.focusIndex - 1)
            verify(layer.index !== 3)
            mouseMove(library,30,30)
            tryVerify(() => !layer.active && !layer.moving)
            compare(library.outbound.filter(entry => entry.name !== "hub-sound").length,0)
            compare(sidebar.currentTab, "")
        }

        function test_partialHoverAndBarShareOneCenterOnRapidPointerChanges() {
            showSection(0)
            const focus = findChild(library,"settingsListFocus")
            const wash = findChild(focus,"listFocusWash")
            const bar = findChild(focus,"listFocusBar")
            const selected = findChild(library,"settingsListSelection")
            const first = findChild(library,"settings.category.overview")
            const second = findChild(library,"settings.category.accounts")
            const last = findChild(library,"settings.category.hud")
            mouseMove(first)
            tryVerify(() => focus.active && !focus.moving)
            verify(!wash.visible)
            function aligned() {
                verify(bar.visible && wash.visible && wash.opacity === 1)
                compare(wash.x - bar.x - bar.width,4)
                verify(wash.width >= second.width * 0.32 && wash.width < second.width * 0.70)
                fuzzyCompare(wash.y + wash.height / 2,bar.y + bar.height / 2,0.01)
                compare(selected.index,0)
                compare(library.outbound.filter(event => event.name === "settings-tab").length,0)
            }
            for (const target of [second,last,second,last]) {
                mouseMove(target)
                aligned()
                wait(23)
                aligned()
            }
            tryVerify(() => !focus.moving)
            aligned()
            fuzzyCompare(bar.y + bar.height / 2,last.y + last.height / 2,0.01)
            // The resident service can publish a position before Qt dispatches
            // an event. The highlight must already reflect the new coordinates.
            const point = second.mapToItem(library,24,16)
            library.pointerX = point.x
            library.pointerY = point.y
            tryCompare(focus,"index",1)
            aligned()
            mouseMove(library,18,18)
            tryVerify(() => !focus.active)
            verify(selected.active)
        }

        function test_returnKeepsThePointerOnTheConfirmedRowFromTheFirstFrame() {
            showSection(5)
            const focus = findChild(library,"settingsListFocus")
            const bar = findChild(focus,"listFocusBar")
            const wash = findChild(focus,"listFocusWash")
            const row = findChild(library,"settings.category.hud")
            mouseMove(row)
            tryVerify(() => focus.active && !focus.moving)
            const center = row.y + row.height / 2
            fuzzyCompare(bar.y + bar.height / 2,center,0.01)
            keyClick(Qt.Key_Escape)
            showList("hud")
            compare(focus.index,5)
            verify(wash.visible)
            fuzzyCompare(bar.y + bar.height / 2,center,0.01)
            fuzzyCompare(wash.y + wash.height / 2,center,0.01)
            wait(40)
            fuzzyCompare(bar.y + bar.height / 2,center,0.01)
            fuzzyCompare(wash.y + wash.height / 2,center,0.01)
        }

        function test_verticalFocusStopsForReducedMotionAndScrollsWithContent() {
            library.libraryModel = {page:"library", cards:[],icons:{}}
            showList()
            library.libraryModel = Object.assign({},library.libraryModel,{reduceMotion:true})
            const header = findChild(library,"readySettingsHeader")
            const layer = findChild(library,"settingsListFocus")
            const line = findChild(layer,"listFocusBar")
            const last = findChild(library,"settings.category.privacy")
            const initialHeight = library.parent.height
            library.parent.height = 420
            try {
                keyClick(Qt.Key_PageUp)
                tryCompare(header, "focusIndex", tabs.length)
                compare(layer.index, tabs.length-1)
                verify(layer.active && !layer.moving)
                fuzzyCompare(line.mapToItem(library,0,line.height/2).y,
                             last.mapToItem(library,0,last.height/2).y,0.5)
                verify(line.mapToItem(library,0,line.height).y <= library.height)
            } finally { library.parent.height = initialHeight }
        }

        function test_onlyConfirmedCategoryCompletesTheFill() {
            showList()
            const fill = findChild(library,"settingsListSelection")
            const wash = findChild(fill,"listSelectionWash")
            const marker = findChild(library,"settingsListFocus")
            const preview = findChild(marker,"listFocusWash")
            const row = findChild(library,"settings.category.storage")
            mouseMove(row)
            tryVerify(() => !marker.moving)
            verify(!fill.active && preview.visible && preview.width < row.width * 0.7)
            showSection(2)
            tryVerify(() => fill.active && !fill.moving)
            compare(fill.index,2)
            const pill = findChild(marker,"listFocusBar")
            compare(wash.x - pill.x - pill.width,4)
            compare(wash.x,preview.x)
            fuzzyCompare(wash.x + wash.width, row.width, 0.01)
            compare(wash.gradient.stops[2].color, wash.gradient.stops[0].color)
            mouseMove(findChild(library,"settings.category.accounts"))
            tryVerify(() => !marker.moving && marker.index === 1)
            verify(preview.visible && preview.width < row.width * 0.7)
            verify(wash.visible && fill.index === 2)
            mouseMove(row)
            verify(!preview.visible && wash.visible)
            mouseMove(library,15,12)
            verify(!marker.active && fill.active)
            showList()
            verify(!fill.active)
        }

        function test_movingInSidebarDoesNotChangeTheOpenDetail() {
            showSection(0)
            const sidebar = findChild(library, "readySettingsHeader")
            const marker = findChild(library, "settingsListFocus")
            mouseMove(findChild(library,"settings.category.storage"))
            tryCompare(marker, "index", 2)
            compare(sidebar.currentTab,"overview")
            verify(findChild(library,"settings.category.overview").sectionSelected)
            compare(library.outbound.length,0)
            mouseMove(library,library.width - 80,250)
            tryVerify(() => !marker.active)
        }

        function test_systemListTracksTheSuppliedRowWithoutChangingTheSource() {
            const row = {left:36,top:81,right:368,bottom:123}
            const popover = {source:"",token:"fixture",right:410,top:60,width:404,height:290,choice:row}
            library.libraryModel = {page:"library",icons:{},cards:[],reduceMotion:true,controls:popover}
            const marker = findChild(library,"systemChoiceFocus")
            const image = findChild(library,"readyControlImage")
            compare(marker.targetRect,Qt.rect(36,81,332,42))
            const layer = findChild(marker,"listFocusBar")
            tryVerify(() => marker.active)
            fuzzyCompare(layer.mapToItem(image,0,layer.height/2).y,102,0.5)
            const second = Object.assign({},row,{top:125,bottom:167})
            library.libraryModel = Object.assign({},library.libraryModel,{controls:Object.assign({},popover,{choice:second})})
            compare(marker.targetRect,Qt.rect(36,125,332,42))
            verify(!marker.moving)
            library.libraryModel = {page:"library",icons:{},cards:[]}
            verify(!marker.active)
        }

        function test_hudOptionsUseOneIndicatorAndDoNotChangeOnHover() {
            showSection(5)
            const option = {id:5,role:"button",value:0,verticalRow:true,title:"Entry",enabled:true,
                            x:8,y:25,width:300,height:40,fontSize:14,color:"#ffffff",stroke:"transparent",
                            fill:"#222222",borderWidth:0,alignment:"left"}
            const fields = {width:828,height:420,version:"options",elements:[
                option, Object.assign({},option,{id:6,y:75}),
                Object.assign({},option,{id:7,y:125,enabled:false})]}
            library.libraryModel = Object.assign({},library.libraryModel,{nativePage:fields,reduceMotion:true})
            const view = findChild(library,"readySettingsProjection")
            const marker = findChild(view,"projectedChoiceFocus")
            mouseMove(view,60,Math.round(95*view.ratio))
            tryVerify(() => !!marker && marker.active)
            fuzzyCompare(marker.targetRect.y,75*view.ratio,0.1)
            const pill = findChild(marker,"listFocusBar")
            const wash = findChild(marker,"listFocusWash")
            fuzzyCompare(wash.x - pill.x - pill.width,4 * view.ratio,0.01)
            mouseMove(view,60,Math.round(145*view.ratio))
            verify(!marker.active)
            compare(library.outbound.filter(command => command.name === "page-input").length,0)
        }

        function test_systemSummaryCanScrollAndDoesNotOpenAnySettings() {
            showList("storage")
            const header = findChild(library,"readySettingsHeader")
            const overview = findChild(library,"readySystemSummary")
            const list = findChild(library,"readySettingsList")
            const panel = {width:header.detailWidth,height:1100,
                elements:[{role:"label",x:2,y:10,width:250,height:32,fontSize:21,title:"Test Mac",bold:true},
                    {role:"panel",x:2,y:450,width:236,height:4,fill:"#44ffffff",radius:2},
                    {role:"panel",x:2,y:450,width:154,height:4,fill:"#ddffffff",radius:2},
                    {role:"label",x:2,y:980,width:320,height:22,fontSize:16,title:"Drive 12"}]}
            library.libraryModel = Object.assign({},library.libraryModel,{settingsSummary:panel,reduceMotion:true})
            tryVerify(() => overview.visible && overview.contentHeight > overview.height)
            compare(header.focusIndex,3)
            verify(overview.x > list.x + list.width)
            compare(overview.y,list.y)
            verify(overview.x + overview.width <= library.width)
            const x = list.x, w = list.width, step = header.rowStep
            keyClick(Qt.Key_Right)
            verify(overview.contentY > 0)
            compare(header.focusIndex,3)
            keyClick(Qt.Key_Left)
            compare(overview.contentY,0)
            keyClick(Qt.Key_Down)
            compare(header.focusIndex,4)
            library.libraryModel = Object.assign({},library.libraryModel,
                {settingsSummary:Object.assign({},panel,{height:1200})})
            compare(header.focusIndex,4)
            verify(overview.visible)
            compare(library.outbound.filter(command => command.name !== "hub-sound").length,0)
            keyClick(Qt.Key_Return)
            checkLastAction("settings-tab","display")
            showSection(3)
            verify(!overview.visible)
            compare(list.x,x)
            compare(list.width,w)
            compare(header.rowStep,step)
            verify(findChild(library,"settings.category.display").sectionSelected)
            // A stale summary sent after the tab reply must stay hidden.
            library.libraryModel = Object.assign({},library.libraryModel,{settingsSummary:panel})
            verify(!overview.visible)
        }

        function test_selectedCategoryStaysInPlaceWhenScrolling() {
            const h = library.parent.height
            library.parent.height = 420
            try {
                showList("privacy")
                const list = findChild(library,"readySettingsList")
                const row = findChild(library,"settings.category.privacy")
                tryVerify(() => list.contentY > 0)
                const top = row.mapToItem(library,0,0).y
                showSection(tabs.length - 1)
                tryVerify(() => Math.abs(row.mapToItem(library,0,0).y-top) < 1)
                compare(row.sectionSelected,true)
            } finally { library.parent.height = h }
        }

        function test_detailDissolvesWithoutMovingChromeOrRestartingForData() {
            showList()
            const motion = findChild(library,"readySettingsDetailMotion")
            const sidebar = findChild(library,"readySettingsList")
            const title = findChild(library,"settingsTitle")
            const wifi = findChild(library,"toolbar.wifi")
            const active = findChild(library,"readyOverlayWidgets")
            tryVerify(() => !motion.moving && !library.changingSettings)
            const position = sidebar.mapToItem(library,0,0)
            const toolbar = wifi.mapToItem(library,0,0)
            showSection(0)
            verify(motion.moving && motion.visible && motion.layer.enabled && !motion.enabled)
            verify(active.layer.enabled && active.enabled)
            verify(!library.changingSettings && !title.layer.enabled)
            tryVerify(() => motion.amount > 0 && motion.amount < 1,400)
            verify(active.opacity > 0 && active.opacity < 1)
            fuzzyCompare(active.opacity + motion.opacity,1,0.01)
            const phase = motion.amount
            library.libraryModel = Object.assign({},library.libraryModel,{unread:2})
            compare(motion.amount,phase)
            compare(sidebar.mapToItem(library,0,0),position)
            compare(wifi.mapToItem(library,0,0),toolbar)
            verify(wifi.enabled && title.opacity === 1)
            tryVerify(() => !motion.moving)
            verify(!motion.visible && !motion.layer.enabled && !active.layer.enabled)
            compare(active.opacity,1)
            const old = findChild(library,"readySettingsProjection")
            const scroll = findChild(library,"readyPageScroll")
            scroll.contentY = 250
            keyClick(Qt.Key_PageDown)
            showSection(1)
            verify(motion.moving && motion.retiringPage === old && !old.enabled)
            compare(old.y,-250)
            const next = findChild(library,"readySettingsProjection")
            verify(next !== old && next.enabled)
            compare(next.fields.version,"accounts")
            compare(sidebar.mapToItem(library,0,0),position)
            tryVerify(() => !motion.moving)
            compare(old.elements.length,0)
            verify(!motion.retiringPage && !motion.retiring)
            showList("accounts")
            const overview = findChild(library,"readySystemSummary")
            library.libraryModel = Object.assign({},library.libraryModel,
                {settingsSummary:{width:520,height:1000,elements:[]}})
            verify(motion.moving && overview.visible && overview.layer.enabled)
            tryVerify(() => !motion.moving)
            verify(!overview.layer.enabled && overview.opacity === 1)
        }

        function test_rapidDetailChangesKeepOnlyTheNewestInputAndStopForReducedMotion() {
            showSection(0)
            const motion = findChild(library,"readySettingsDetailMotion")
            tryVerify(() => !motion.moving)
            showSection(2)
            showSection(3)
            showSection(5)
            verify(motion.moving)
            compare(findChild(library,"readySettingsProjection").fields.version,"hud")
            keyClick(Qt.Key_Down)
            keyClick(Qt.Key_Return)
            const input = library.outbound.filter(item => item.name === "page-input")
            compare(input.length,1)
            compare(JSON.parse(input[0].value).version,"hud")
            library.libraryModel = Object.assign({},library.libraryModel,{reduceMotion:true})
            verify(!motion.visible && !motion.moving && !motion.retiring && !motion.retiringPage)
            compare(motion.amount,1)
            showSection(2)
            verify(motion.moving)
            library.libraryModel = {page:"library",libraryItems:[],icons:{},cards:[],reduceMotion:true}
            verify(!motion.visible && !motion.moving && !motion.retiring && !motion.current)
            compare(motion.amount,1)
        }

        function test_categoriesBeforeDetails() {
            showList()
            const header = findChild(library,"readySettingsHeader")
            const list = findChild(library,"readySettingsList")
            verify(header.visible && header.listOnly)
            verify(!findChild(library,"readyPreferences").visible)
            verify(!findChild(library,"readyOverlayWidgets").visible)
            compare(header.currentTab, "")
            compare(header.focusIndex, 1)
            compare(list.x,header.inset)
            verify(list.x + list.width < header.detailX)
            verify(!findChild(library,"settings.category.overview").sectionSelected)
            keyClick(Qt.Key_Down)
            compare(header.focusIndex, 2)
            keyClick(Qt.Key_PageDown)
            compare(header.focusIndex, 3)
            keyClick(Qt.Key_Right)
            compare(header.focusIndex, 3)
            compare(library.outbound.filter(entry => entry.name !== "hub-sound").length, 0)
            keyClick(Qt.Key_Return)
            checkLastAction("settings-tab", "storage")
            showSection(2)
            verify(!header.listOnly)
            compare(header.currentTab, "storage")
            verify(findChild(library,"readyOverlayWidgets").visible)
            verify(list.x + list.width < header.detailX)
            keyClick(Qt.Key_Escape)
            checkLastAction("settings-back", "")
            showList("storage")
            tryCompare(header, "focusIndex", 3)
            keyClick(Qt.Key_Escape)
            checkLastAction("settings-back", "")
        }

        function test_indexStartsOnRequestedItemEvenOnFirstModelAndScrolls() {
            library.libraryModel = {page:"library", cards:[],icons:{}}
            const header = findChild(library,"readySettingsHeader")
            const list = findChild(library,"readySettingsList")
            const h = library.parent.height
            library.parent.height = 420
            try {
                showList("privacy")
                tryCompare(header,"focusIndex",tabs.length)
                tryVerify(() => list.contentY > 0 && list.contentY + list.height >= list.contentHeight - 1)
                keyClick(Qt.Key_Up)
                compare(header.focusIndex,tabs.length - 1)
                library.libraryModel = Object.assign({}, library.libraryModel, {unread:2})
                compare(header.focusIndex,tabs.length - 1)
                keyClick(Qt.Key_Return)
                checkLastAction("settings-tab", "controllers")
            } finally { library.parent.height = h }
        }

        function test_clickOpensOnlyChosenCategory() {
            showList("hud")
            const header = findChild(library,"readySettingsHeader")
            tryCompare(header, "focusIndex", 6)
            const item = findChild(library,"settings.category.display")
            mouseMove(item)
            compare(library.outbound.length,0)
            mouseClick(item)
            checkLastAction("settings-tab","display")
            showSection(3)
            verify(findChild(library,"settings.category.display").sectionSelected)
            showList("display")
            tryCompare(header, "focusIndex", 4)
            mouseClick(findChild(library,"settings.category.overview"))
            checkLastAction("settings-tab","overview")
        }

        function test_dualCaptionFitsPreview() {
            const text = compactGraph.children.find(child => child.text === compactGraph.dataModel.label)
            verify(text !== undefined)
            for (const scale of [0.75, 1, 1.5, 2]) {
                compactGraph.ratio = scale
                tryVerify(() => text.paintedWidth > 0 && text.paintedWidth <= text.width + 1)
                verify(!text.truncated)
            }
        }

        function test_tabsAndBack() {
            showSection(0)
            const header = findChild(library, "readySettingsHeader")
            verify(header.visible)
            verify(findChild(library, "readyOverlayHeader").visible)
            verify(!findChild(library,"nav.library").enabled)
            library.inputKind = "Controller"
            keyClick(Qt.Key_PageUp)
            checkLastAction("settings-tab", "privacy")
            showSection(tabs.length - 1)
            keyClick(Qt.Key_PageDown)
            checkLastAction("settings-tab", "overview")
            library.inputKind = "Tastiera"
            showSection(1)
            keyClick(Qt.Key_PageDown)
            checkLastAction("settings-tab", "storage")
            showSection(2)
            mouseClick(findChild(header,"settingsBack"))
            checkLastAction("settings-leave", "")
            library.outbound = []
            keyClick(Qt.Key_Escape)
            checkLastAction("settings-back", "")
        }

        // One line for the whole header: the arrow has no box of its own.
        function test_arrowIsUnderlinedAndLeavesSettings() {
            showSection(2)
            library.inputActive = true
            const header = findChild(library,"readySettingsHeader")
            const back = findChild(library,"settingsBack")
            const line = findChild(library,"hubTabUnderline")
            verify(back.color === undefined && back.border === undefined)
            mouseMove(library, library.width / 2, library.height / 2)
            tryVerify(() => !line.visible)
            mouseMove(back, 20, 20)
            tryVerify(() => line.visible && line.opacity === 1 && !line.moving)
            compare(line.width, 23)
            compare(line.height, 2.5)
            compare(line.x + line.width / 2, back.x + back.width / 2 + 0.5)
            const top = line.y
            mouseMove(findChild(library,"toolbar.audio"))
            tryVerify(() => !line.moving && line.x > library.width / 2)
            compare(line.y, top)
            mouseMove(library, library.width / 2, library.height / 2)
            tryVerify(() => !line.visible)

            // With the keyboard or a pad: the same line, then Enter leaves.
            header.focusIndex = 1
            library.navigating = true
            keyClick(Qt.Key_Up)
            compare(header.focusIndex, 0)
            tryVerify(() => line.visible && !line.moving && Math.abs(line.x + line.width / 2 - back.x - back.width / 2) < 1)
            keyClick(Qt.Key_Right)
            tryVerify(() => !line.moving && line.x > library.width / 2)
            keyClick(Qt.Key_Left)
            compare(header.focusIndex, 0)
            library.outbound = []
            keyClick(Qt.Key_Return)
            checkLastAction("settings-leave", "")
            verify(!library.outbound.some(action => action.name === "settings-back"))
        }

        // A page inside a category, such as the shared engines, has no row of
        // its own: the open category leads back to its controls.
        function test_openCategoryIsRequestedAgain() {
            showSection(2)
            mouseClick(findChild(library,"settings.category.storage"))
            checkLastAction("settings-tab", "storage")
        }

        function test_keyboardCanReachTabsFromPageControls() {
            showSection(0)
            keyClick(Qt.Key_Tab)
            const header = findChild(library, "readySettingsHeader")
            const details = findChild(library, "readySettingsProjection")
            keyClick(Qt.Key_Left)
            compare(header.focusIndex, 1)
            keyClick(Qt.Key_Down)
            compare(header.focusIndex, 2)
            keyClick(Qt.Key_Right)
            compare(header.focusIndex, -1)
            compare(details.selected, 0)
            keyClick(Qt.Key_Left)
            keyClick(Qt.Key_Down)
            keyClick(Qt.Key_Return)
            checkLastAction("settings-tab", "accounts")
        }

        function test_hudFollowsPerformanceAndKeepsContentReachable() {
            showSection(4)
            library.inputKind = "Controller"
            keyClick(Qt.Key_PageDown)
            checkLastAction("settings-tab", "hud")
            showSection(5)
            keyClick(Qt.Key_Down)
            keyClick(Qt.Key_Return)
            tryVerify(() => library.outbound.some(action => action.name === "page-input"))
            keyClick(Qt.Key_Escape)
            checkLastAction("settings-back", "")
        }

        function test_menuStaysInsideVisiblePageAfterScrolling() {
            showSection(3)
            const item = {id: 14, role: "menu", title: "Profilo", x: 726, y: 1200,
                          width: 76, height: 32, enabled: true, fontSize: 14, value: 1,
                          alignment: "left", color: "#ffffff", fill: "#26312a", stroke: "transparent",
                          options: Array.from({length: 12}, (_, n) => ({title: "Opzione " + n, enabled: n !== 2}))}
            const fields = Object.assign({}, library.libraryModel.nativePage, {elements: [item]})
            library.libraryModel = Object.assign({}, library.libraryModel, {nativePage: fields})
            const view = findChild(library, "readySettingsProjection")
            const header = findChild(library, "readySettingsHeader")
            view.selected = -1
            view.move(1)
            view.activate()
            const menu = findChild(view, "readyOptionsMenu")
            tryVerify(() => menu && menu.visible && menu.height > 0)
            const pos = menu.mapToItem(library, 0, 0)
            verify(pos.y >= header.detailY - 1)
            verify(pos.y + menu.height <= library.height + 1)
            verify(pos.x + menu.width <= library.width + 1)
            view.move(1)
            compare(view.menuSelected, 3)
            view.activate()
            compare(view.menuID, -1)
            const clicks = library.outbound.filter(event => event.name === "page-input")
            compare(clicks.length, 1)
            compare(JSON.parse(clicks[0].value).value, 3)
        }

        function test_scrollMovesContentWithHeaderFixed() {
            showSection(3)
            const header = findChild(library, "readySettingsHeader")
            const y = header.y
            keyClick(Qt.Key_Down)
            keyClick(Qt.Key_Return)
            tryVerify(() => library.outbound.some(action => action.name === "page-input"))
            compare(header.y, y)
            compare(header.currentTab, "display")
            mouseClick(header, header.inset + header.railWidth / 2, header.detailY + 4 * header.rowStep + 22)
            checkLastAction("settings-tab", "performance")
        }
    }
}
