// SPDX-License-Identifier: GPL-3.0-only
pragma ComponentBehavior: Bound
import QtQuick
import QtTest
import ".."

Item {
    width: 900
    height: 620
    ReadyLibrary { id: library; anchors.fill: parent }
    TestCase {
        name: "SocialNavigation"
        when: windowShown

        function node(id, role, x, y, width, height, context, more) {
            return Object.assign({id, role, x, y, width, height, context, enabled: true, fontSize: 14,
                title: "", color: "#ffffff", fill: "#00000000", stroke: "transparent", alignment: "left",
                borderWidth: 0, value: 0, options: [], rows: []}, more)
        }
        function social() {
            const ids = ["friends", "requests", "add"]
            const tabs = ids.map(id => ({id, title: id}))
            const nav = []
            for (let i = 0; i < tabs.length; i++) {
                nav.push(node(i + 1, "button", 52 + i * 139, 88, 126, 38, "social.nav." + ids[i], {title: ids[i]}))
            }
            nav.push(node(5, "menu", 673, 89, 168, 36, "social.presence",
                {title:"Online", options:["Online", "Away", "Busy", "Invisible"].map(title => ({title, enabled:true}))}))
            const body = [
                node(0, "list", 0, 57, 265, 396, "roster", {
                    rows: [{kind:"header", title:"Friends", badge:"2"}, {kind:"contact", title:"Ada", badge:"4"},
                           {kind:"contact", title:"Alex"}], value:1}),
                node(1, "menu", 670, 10, 112, 35, "social.options", {
                    value:-1, title:"Options",
                    options:["History", "Remove", "Block"].map(title => ({title, enabled: true}))}),
                node(2, "list", 315, 70, 467, 333, "messages", {
                    rows: Array.from({length: 14}, (_, i) => ({kind:"message", outgoing: i % 2 !== 0,
                        title:"Preview", timestamp:"12:00", detail: "Sample " + i})), value:13}),
                node(3, "input", 315, 409, 367, 44, "", {text:"", placeholder:"...", maxUTF8Bytes:4096}),
                node(4, "button", 694, 409, 88, 44, "social.send", {title:"Send"}),
                node(5, "menu", 102, 8, 118, 34, "social.filter", {
                    title:"All", options:[{title:"All",enabled:true},{title:"Online",enabled:true}]}),
                node(6, "button", 229, 8, 34, 34, "social.nav.refresh", {title:"↻"})]
            return {schema:1, page:"social", settingsTabs:tabs, settingsTab:"friends", icons:{}, cards:[],
                nativePageCoversContent:true, socialNavigation:{width:900,height:148,version:"nav",elements:nav},
                nativePage:{width:782,height:453,version:"page",elements:body,background:"transparent"}}
        }
        function init() {
            library.libraryModel = social()
            library.inputActive = true
            library.inputKind = "Controller"
            library.forceActiveFocus()
            library.outbound = []
            const nav = findChild(library, "readySocialHeader")
            const doc = findChild(library, "readySettingsProjection")
            nav.closeFloatingMenu()
            doc.closeFloatingMenu()
            nav.selected = -1
            doc.selected = -1
        }
        function inputs(name) {
            return library.outbound.filter(command => command.name === name).map(command => JSON.parse(command.value))
        }

        function test_lineFollowsMouseAndControllerWithoutChangingConversation() {
            const nav = findChild(library, "readySocialHeader")
            const indicator = findChild(nav, "socialTabUnderline")
            const model = social()
            model.reduceMotion = true
            library.libraryModel = model
            mouseMove(library, 10, 5)
            compare(indicator.center, 115)
            compare(indicator.width, 102)
            compare(nav.tabs.length, model.settingsTabs.length)
            const last = nav.tabs[nav.tabs.length - 1]
            const lastCenter = last.x + last.width / 2
            mouseMove(library, lastCenter, 98)
            compare(indicator.center, lastCenter)
            keyClick(Qt.Key_Right)
            compare(indicator.center, 115 + 139)
            compare(nav.section, "friends")
            mouseMove(library, lastCenter - 5, 98)
            compare(indicator.center, lastCenter)
            mouseMove(library, 450, 350)
            compare(indicator.center, 115)
            compare(inputs("social-input").length, 0)
            compare(inputs("page-input").filter(item => !item.scroll).length, 0)
        }

        function test_lineRetargetsWhenCrossingDifferentWidthTabs() {
            const nav = findChild(library, "readySocialHeader")
            const indicator = findChild(nav, "socialTabUnderline")
            const model = social()
            model.socialNavigation.elements[1].width = 95
            library.libraryModel = model
            mouseMove(library, 115, 98)
            tryVerify(() => !indicator.moving && indicator.center === 115)
            mouseMove(library, 220, 98)
            tryVerify(() => indicator.moving && indicator.center > 115 && indicator.width < 102)
            const currentX = indicator.center
            const currentWidth = indicator.width
            // Change the target in this frame, before keyClick can advance the clock.
            library.navigating = true
            nav.selected = nav.current.id
            fuzzyCompare(indicator.center,currentX,0.1)
            fuzzyCompare(indicator.width,currentWidth,0.1)
            tryVerify(() => !indicator.moving && indicator.center === 115)
            compare(indicator.width, 102)
            compare(nav.section, "friends")
        }

        function test_refreshWhilePointingDoesNotResetTheLineOrFocus() {
            const nav = findChild(library, "readySocialHeader")
            const line = findChild(nav, "socialTabUnderline")
            library.libraryModel = Object.assign(social(), {reduceMotion:true})
            mouseMove(library, 95, 98)
            keyClick(Qt.Key_Right)
            compare(nav.selected, 2)
            compare(line.center, 254)
            const refreshed = Object.assign(social(), {reduceMotion:true, unread:5})
            refreshed.nativePage.elements[2].rows[1].detail = "Updated message"
            refreshed.socialNavigation.elements[1].title = "Requests (2)"
            refreshed.socialNavigation.elements[1].width = 131
            library.libraryModel = refreshed
            compare(nav.selected, 2)
            compare(line.center, 256.5)
            compare(line.width, 107)
            compare(nav.section, "friends")
            compare(inputs("social-input").length, 0)
        }

        function test_contactsIgnoreHeadingsAndMoveWithoutSelecting() {
            const doc = findChild(library, "readySettingsProjection")
            const marker = findChild(doc, "projectedListFocus")
            verify(!!marker)
            mouseMove(library,122,213)
            verify(!marker.active)
            mouseMove(library,122,256)
            tryVerify(() => marker.active)
            const first = Qt.rect(0,36,265,64)
            tryCompare(marker, "targetRect", first, 575)
            mouseMove(library,122,321)
            tryCompare(marker, "active", true)
            tryCompare(marker, "targetRect", Qt.rect(0,100,265,64), 575)
            compare(inputs("page-input").filter(item => !item.scroll).length,0)
            keyClick(Qt.Key_Down)
            tryCompare(marker, "targetRect", first)
            mouseMove(library,122,213)
            tryVerify(() => !marker.active)
            mouseMove(library,446,322)
            verify(!marker.active)
        }

        function test_menuFeedbackIgnoresDisabledOptions() {
            const model = social()
            model.nativePage.elements[1].options[1].enabled = false
            library.libraryModel = model
            const doc = findChild(library, "readySettingsProjection")
            mouseClick(library,773,165)
            tryCompare(doc,"menuID",1)
            const menu = findChild(doc,"readyOptionsMenu")
            const marker = findChild(menu,"menuListFocus")
            mouseMove(menu,30,menu.rowHeight/2)
            tryVerify(() => marker.active)
            mouseMove(menu,30,menu.rowHeight*1.5)
            tryVerify(() => !marker.active)
            keyClick(Qt.Key_Down)
            tryVerify(() => marker.active)
            compare(marker.targetRect.y,2*menu.rowHeight)
            mouseMove(menu,30,menu.rowHeight/2)
            tryCompare(marker,"targetRect",Qt.rect(0,0,menu.width,menu.rowHeight))
            keyClick(Qt.Key_Escape)
            verify(!marker.active)
            compare(inputs("page-input").filter(item => !item.scroll).length,0)
        }

        function test_toolbarAboveSocialKeepsPresenceSeparate() {
            const nav = findChild(library,"readySocialHeader")
            keyClick(Qt.Key_Up)
            compare(nav.selected,-1)
            compare(library.keyboardFocus,"nav.friends")
            keyClick(Qt.Key_Right)
            compare(library.keyboardFocus,"toolbar.record")
            keyClick(Qt.Key_Left)
            keyClick(Qt.Key_Left)
            compare(library.keyboardFocus,"nav.browse")
            keyClick(Qt.Key_Left)
            keyClick(Qt.Key_Left)
            compare(library.keyboardFocus,"nav.library")
            keyClick(Qt.Key_Return)
            verify(library.outbound.some(command => command.name === "hub-tab" && command.value === "home"))
            keyClick(Qt.Key_Down)
            compare(nav.selected,nav.current.id)
            compare(library.keyboardFocus,"")
            mouseClick(findChild(library,"toolbar.audio"))
            tryVerify(() => library.outbound.some(command => command.name === "audio-controls"))
            compare(nav.menuID,-1)
            mouseClick(library,745,98)
            tryCompare(nav,"menuID",5)
            keyClick(Qt.Key_Escape)
        }

        function test_librarySocialAndSettingsKeepTheToolbarAndBackdropContinuous() {
            const shelf = {page:"library",libraryTab:"home",icons:{},libraryItems:[],cards:[]}
            const settings = {page:"settings-list",settingsTabs:[{id:"overview",title:"General"}],
                settingsListFocus:"overview",settingsSummary:{width:520,height:700,elements:[]},cards:[],icons:{}}
            library.libraryModel = Object.assign({},shelf,{reduceMotion:true})
            const captions = findChild(library,"readyLibraryCaptions")
            const wifi = findChild(library,"toolbar.wifi")
            const origin = wifi.mapToItem(library,0,0)
            const shade = findChild(library,"sectionShade")
            verify(shade.visible)
            compare(shade.color,"#8a000000")
            const nav = findChild(library,"readySocialHeader")
            const overview = findChild(library,"readySystemSummary")
            library.libraryModel = social()
            const socialPage = findChild(library,"readyOverlayWidgets")
            const tab = findChild(library,"nav.friends")
            const place = tab.mapToItem(library,0,0)
            verify(library.changingSettings && nav.visible)
            verify(tab.selected && tab.enabled)
            compare(captions.opacity,1)
            compare(shade.opacity,1)
            // The tabs stay. The sections come in with the page below them.
            library.socialProgress = 0.60
            verify(!nav.layer.enabled && !captions.layer.enabled)
            compare(captions.opacity,1)
            verify(nav.opacity > 0 && nav.opacity < 1)
            compare(nav.opacity,socialPage.opacity)
            compare(tab.mapToItem(library,0,0),place)
            compare(wifi.mapToItem(library,0,0),origin)
            const phase = library.socialProgress
            library.libraryModel = Object.assign({},social(),{unread:3})
            compare(library.socialProgress,phase)
            tryVerify(() => !library.changingSettings)
            verify(captions.visible && captions.enabled && !nav.layer.enabled)
            compare(nav.opacity,1)
            compare(shade.opacity,1)
            library.libraryModel = settings
            verify(library.changingSettings && nav.visible && !nav.enabled)
            verify(socialPage.visible && !socialPage.enabled)
            compare(nav.opacity,1)
            compare(shade.opacity,1)
            tryVerify(() => library.settingsProgress > 0.2 && library.settingsProgress < 0.9)
            fuzzyCompare(library.sectionDepth,1,0.001)
            compare(shade.opacity,1)
            compare(wifi.mapToItem(library,0,0),origin)
            verify(captions.opacity < 1 && !captions.enabled && tab.selected && overview.visible)
            tryVerify(() => !library.changingSettings)
            verify(!captions.visible)
            verify(!nav.visible && !socialPage.visible && !library.socialModel)
            compare(overview.opacity,1)
            library.libraryModel = social()
            verify(overview.visible && !overview.enabled)
            compare(shade.opacity,1)
            tryVerify(() => !library.changingSettings)
            verify(!overview.visible && !library.settingsModel)
            library.libraryModel = shelf
            compare(shade.opacity,1)
            compare(nav.opacity,1)
            verify(nav.visible && !nav.enabled)
            tryVerify(() => !library.changingSettings)
            verify(!nav.visible && !library.socialModel && shade.visible)
            verify(findChild(library,"nav.library").selected && !tab.selected)
            compare(captions.opacity,1)
            compare(wifi.mapToItem(library,0,0),origin)
        }

        function test_reverseMidTransitionAndReleaseAllOutgoingPagesWithReducedMotion() {
            const shelf = {page:"library",libraryItems:[],cards:[],icons:{}}
            library.libraryModel = Object.assign({},shelf,{reduceMotion:true})
            library.libraryModel = social()
            tryVerify(() => library.socialProgress > 0.12 && library.socialProgress < 0.80,400)
            const phase = library.socialProgress
            library.libraryModel = shelf
            fuzzyCompare(library.socialProgress,phase,0.001)
            library.libraryModel = {page:"settings-list",settingsTabs:[],cards:[],icons:{}}
            fuzzyCompare(library.socialProgress,phase,0.001)
            compare(library.settingsProgress,0)
            library.libraryModel = Object.assign({},social(),{reduceMotion:true})
            verify(!library.changingSettings && !library.settingsModel)
            compare(library.socialProgress,1)
            compare(library.settingsProgress,0)
            verify(!findChild(library,"readySocialHeader").layer.enabled)
            library.libraryModel = Object.assign({},shelf,{reduceMotion:true})
            verify(!library.changingSettings && !library.settingsModel && !library.socialModel)
            compare(library.sectionDepth,0)
        }

        function test_leavingSocialWithAnOpenPopupDoesNotBlockTheNextPage() {
            library.libraryModel = Object.assign({},social(),{reduceMotion:true})
            const nav = findChild(library,"readySocialHeader")
            mouseClick(library,745,98)
            tryCompare(nav,"menuID",5)
            library.libraryModel = {page:"settings",settingsTab:"overview",
                settingsTabs:[{id:"overview",title:"General"}],icons:{},cards:[],
                nativePageCoversContent:true,nativePage:{width:520,height:700,elements:[],version:"settings"}}
            verify(library.changingSettings && !nav.enabled)
            const wifi = findChild(library,"toolbar.wifi")
            verify(wifi.enabled)
            mouseClick(wifi)
            tryVerify(() => library.outbound.some(command => command.name === "wifi-controls"))
            tryVerify(() => !library.changingSettings)
            verify(!library.socialModel && !nav.visible)
            const withoutHeader = social()
            delete withoutHeader.socialNavigation
            withoutHeader.reduceMotion = true
            library.libraryModel = withoutHeader
            verify(!library.socialPage && !library.socialModel)
            compare(findChild(library,"readySettingsProjection").fields.version,"page")
        }

        function test_choosingAContactKeepsTheRoster() {
            // The conversation adds parts to the page. The list beside it is the
            // same one, where it was, and is not built again.
            const contacts = Array.from({length:40},(_,i) => ({kind:"contact",title:"C"+i,detail:"Online"}))
            const roster = value => ({id:0,role:"list",x:0,y:0,width:290,height:400,enabled:true,fontSize:14,rows:contacts,value:value,context:"social.roster"})
            const text = (id,title) => ({id:id,role:"text",title:title,x:330,y:20*id,width:200,height:20,enabled:true,fontSize:14,value:0,color:"#fff",fill:"transparent"})
            const show = elements => {
                const model = social()
                model.nativePage = {width:700,height:404,background:"transparent",version:"p"+elements.length,elements:elements}
                library.libraryModel = model
            }
            const lists = () => {
                const found = []
                const visit = item => { if (item.revealLatest) found.push(item); for (const child of item.children || []) visit(child) }
                visit(findChild(library,"readySettingsProjection"))
                return found
            }
            show([roster(-1),text(1,"Choose")])
            const before = lists()[0]
            before.contentY = 300
            const row = before.itemAtIndex(8)
            show([roster(8),text(1,"C8"),text(2,"Online"),text(3,"Hello")])
            compare(lists().length,1)
            verify(lists()[0] === before)
            compare(before.contentY,300)
            verify(before.itemAtIndex(8) === row)
            show([roster(-1)])
            verify(lists()[0] === before)
        }

        function test_leavingTheConversationGivesTheKeysBackToTheShelf_data() {
            return [{tag:"contact chosen", editor:false}, {tag:"writing a message", editor:true}]
        }
        function test_leavingTheConversationGivesTheKeysBackToTheShelf(row) {
            // The page that had the keys is disabled when it leaves. Nobody else
            // asked for them, and the keyboard and the controller did nothing.
            const shelf = {page:"library",libraryTab:"browse",hubCount:2,hubIndex:0,cards:[],icons:{},
                libraryItems:[{id:"game.a",gameID:"a",title:"A",primary:"Play"},{id:"game.b",gameID:"b",title:"B",primary:"Play"}]}
            const doc = findChild(library,"readySettingsProjection")
            keyClick(Qt.Key_Down)
            if (row.editor) {
                keyClick(Qt.Key_Return)
                tryVerify(() => findChild(doc,"readyChatDraft").activeFocus)
            }
            library.libraryModel = shelf
            tryVerify(() => !library.changingSettings && library.activeFocus)
            library.outbound = []
            keyClick(Qt.Key_Right)
            compare(library.hubIndex,1)
            verify(library.outbound.some(command => command.name === "hub-select" && command.value === "game.b"))
            keyClick(Qt.Key_PageDown)
            verify(library.outbound.some(command => command.name === "social"))
        }

        function test_fixedHeaderAndBothPanes() {
            const nav = findChild(library, "readySocialHeader")
            const doc = findChild(library, "readySettingsProjection")
            const root = findChild(library, "readyOverlayWidgets")
            verify(nav.visible)
            verify(findChild(library, "readyOverlayHeader").visible)
            for (const id of ["nav.library", "nav.browse", "nav.friends"]) {
                const tab = findChild(library, id)
                verify(tab.visible && tab.enabled)
                compare(tab.selected, id === "nav.friends")
                verify(tab.mapToItem(library, 0, tab.height).y < nav.tabs[0].y)
            }
            compare(nav.bodyY, 148)
            compare(root.x, 59)
            compare(root.y, 148)
            compare(doc.width, 782)
            compare(doc.ratio, 1)
            compare(nav.tabs.length, library.libraryModel.settingsTabs.length)
            for (let i = 0; i < nav.tabs.length; ++i) {
                mouseClick(library, 95 + i * 139, 98)
                const controls = inputs("social-input")
                compare(controls.length, i+1)
                compare(controls[i].id,i+1)
                compare(controls[i].version,"nav")
            }
            mouseClick(findChild(library, "nav.browse"))
            verify(library.outbound.some(command => command.name === "hub-tab" && command.value === "browse"))
            compare(inputs("page-input").filter(item => !item.scroll).length,0)
            mouseClick(library,100,253)
            const rows = inputs("page-input").filter(item => !item.scroll)
            compare(rows.length,1)
            compare(rows[0].context,"roster")
            compare(rows[0].value,1)
            compare(rows[0].version,"page")
        }

        function test_keyboardChangesTabAndReachesFriends() {
            const nav = findChild(library, "readySocialHeader")
            const doc = findChild(library, "readySettingsProjection")
            keyClick(Qt.Key_PageDown)
            verify(library.outbound.some(command => command.name === "social-tab" && command.value === "requests"))
            // The sections are part of one walk through the header's tabs.
            keyClick(Qt.Key_PageUp)
            compare(library.outbound.pop().value, "browse")
            library.libraryModel = Object.assign(social(), {settingsTab:"add"})
            keyClick(Qt.Key_PageDown)
            const last = library.outbound.pop()
            compare(last.name + " " + last.value, "hub-tab home")
            keyClick(Qt.Key_PageUp)
            compare(library.outbound.pop().value, "requests")
            library.libraryModel = social()
            keyClick(Qt.Key_Right)
            compare(nav.selected,2)
            keyClick(Qt.Key_Down)
            compare(doc.selected,0)
            compare(nav.selected,-1)
            keyClick(Qt.Key_Down)
            tryVerify(() => inputs("page-input").some(item => item.context === "roster" && item.value === 2))
            keyClick(Qt.Key_Up)
            compare(doc.selected,5)
            keyClick(Qt.Key_Right)
            compare(doc.selected,6)
            keyClick(Qt.Key_Down)
            compare(doc.selected,0)
            keyClick(Qt.Key_Left)
            compare(doc.selected,5)
            keyClick(Qt.Key_Up)
            compare(nav.selected,1)
            compare(doc.selected,-1)
            keyClick(Qt.Key_Escape)
            verify(library.outbound.some(command => command.name === "back"))
        }

        function test_downSelectsFirstContactWithoutActivation() {
            const model = social()
            model.nativePage.elements[0].value = -1
            library.libraryModel = model
            keyClick(Qt.Key_Down)
            const rows = inputs("page-input").filter(item => !item.scroll)
            compare(rows.length, 1)
            compare(rows[0].context, "roster")
            compare(rows[0].value, 1)
            verify(!rows[0].activate)
        }

        function test_enterFromRosterOnlyFocusesEditor() {
            const doc = findChild(library,"readySettingsProjection")
            keyClick(Qt.Key_Down)
            keyClick(Qt.Key_Return)
            compare(doc.selected, 3)
            tryVerify(() => findChild(doc,"readyChatDraft").activeFocus)
            compare(inputs("page-input").filter(item => !item.scroll).length, 0)
            keyClick(Qt.Key_Up)
            compare(doc.selected, 1)
            verify(!findChild(doc,"readyChatDraft").activeFocus)
            keyClick(Qt.Key_Left)
            compare(doc.selected, 0)
        }

        function test_presenceMenuExtendsBeyondTheHeader() {
            const nav = findChild(library,"readySocialHeader")
            mouseClick(library,745,98)
            tryCompare(nav,"menuID",5)
            const menu = findChild(nav,"readyOptionsMenu")
            tryVerify(() => menu.visible && menu.height >= 128)
            verify(menu.y + menu.height > nav.bodyY)
            keyClick(Qt.Key_Down)
            keyClick(Qt.Key_Return)
            tryVerify(() => inputs("social-input").some(item => item.id === 5 && item.value === 1))
            mouseClick(library,745,98)
            keyClick(Qt.Key_Escape)
            compare(nav.menuID,-1)
            verify(!library.outbound.some(command => command.name === "back"))
        }

        function test_messagesStayAboveComposer() {
            const doc = findChild(library,"readySettingsProjection")
            const draft = findChild(doc,"readyChatDraft")
            tryVerify(() => !!findChild(doc,"social.sent") && !!findChild(doc,"social.received"))
            const outgoing = findChild(doc,"social.sent")
            const incoming = findChild(doc,"social.received")
            verify(outgoing.mapToItem(library,0,0).x > incoming.mapToItem(library,0,0).x)
            verify(draft.mapToItem(library,0,0).y >= 550)
            mouseClick(library,773,165)
            tryCompare(doc,"menuID",1)
            keyClick(Qt.Key_Escape)
            compare(doc.menuID,-1)
            compare(inputs("page-input").filter(item => !item.scroll).length,0)
        }
    }
}
