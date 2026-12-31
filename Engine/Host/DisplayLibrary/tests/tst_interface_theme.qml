// SPDX-License-Identifier: GPL-3.0-only
import QtQuick
import QtTest
import ".."

Item {
    width: 1200
    height: 760
    ReadyLibrary { id: library; anchors.fill: parent }
    TestCase {
        name: "InterfaceTheme"
        when: windowShown
        function test_accountAndSettingsUseOneBackdrop() {
            const base = {page:"settings-interface",cards:[],icons:{},themeShift:-0.77}
            library.libraryModel = base
            const background = findChild(library,"readyColorBackdrop")
            const shade = findChild(library,"sectionShade")
            const before = background.mood.slice()
            compare(shade.color,"#8a000000")
            library.libraryModel = Object.assign({},base,{setup:{accountOverlay:true,hueShift:-0.77}})
            compare(findChild(library,"setupShade").color,shade.color)
            verify(!findChild(library,"readyShaderIntro").visible)
            compare(background.mood,before)
            library.libraryModel = base
            compare(background.mood,before)
        }

        function test_rapidPaletteChangesKeepTheClockAndUseTheShortArc() {
            const backdrop = findChild(library,"readyColorBackdrop")
            library.backdropAvailable = true
            function show(shift, reduced) {
                library.libraryModel = {page:"settings-interface",cards:[],icons:{},
                                        themeShift:shift,reduceMotion:reduced}
            }
            show(4.0, true)
            backdrop.phase = 17
            tryVerify(() => Math.abs(backdrop.place.x-4) < 0.0001)
            show(-4.0, false)
            wait(100)
            verify(Math.abs(backdrop.place.x) > 3.9)
            const displayed = backdrop.place.x
            show(1.0, false)
            fuzzyCompare(Math.sin(0.75*backdrop.place.x),Math.sin(0.75*displayed),0.01)
            wait(100)
            verify(Math.abs(backdrop.place.x-1) > 0.1)
            tryVerify(() => Math.abs(backdrop.place.x-1) < 0.0001)
            compare(backdrop.phase,17)
            show(-1.0,true)
            tryVerify(() => Math.abs(backdrop.place.x+1) < 0.0001)
            library.backdropAvailable = false
        }

        function test_setupAndLibraryKeepTheSameHue() {
            const backdrop = findChild(library, "readyColorBackdrop")
            const item = { id:"game.test", title:"Test", mood:[0.77,-0.5,0.3,0.8] }
            const base = { page:"library", icons:{}, cards:[], hubIndex:0, hubCount:1,
                           libraryItems:[item], reduceMotion:true, themeShift:-0.77 }
            library.libraryModel = Object.assign({},base,{setup:{hueShift:-0.77}})
            compare(backdrop.mood[0], -0.77)
            library.libraryModel = base
            compare(backdrop.mood[0], -0.77)
            compare(backdrop.mood,[ -0.77, 0, 0, 0 ])
            library.libraryModel = Object.assign({},base,{themeShift:0,page:"settings-interface"})
            compare(backdrop.mood[0], 0)
        }
    }
}
