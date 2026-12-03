// =============================================================================
// WindowPlacementGroupsFocusedTests — saved window placement groups, local preference, screen fit
// =============================================================================
//
// Deterministic checks, no audio device, no window on the desktop:
//   * WindowPlacementGroupSet: group 1 always, one active group, stable numbers (max + 1), rename,
//     delete (never the last; active -> first remaining);
//   * WindowPlacementGroupsCoordinator with the production save sequence (Save / Save As capture
//     the active group, committed and remembered as preference only on success; autosave stores
//     the groups as they are; switching saves nothing; create / rename / delete mark dirty);
//   * the project file round trip through the production `Session::saveProjectToFile` and
//     `readProjectFile`, legacy files, two projects, two machine-local settings files
//     (Niclas / Conny), preference fallback without overwriting the preference;
//   * window_screen_fit on synthetic screens (large -> laptop, disconnected screen, negative
//     coordinates, DPI-scaled work areas, fixed-size plugin editor, minimum size) and a real
//     DocumentWindow (not on the desktop) restored through `applyProjectWindowBoundsClamped`:
//     the fit changes only the displayed window, "+" then Save keeps the large group;
//   * WindowPlacementGroupStrip geometry: names, numbers, compact form, never outside its bounds.
// Exit 0 = all green.
// =============================================================================

#include "app/ProjectMainWindowBounds.h"
#include "app/WindowPlacementGroups.h"
#include "app/WindowPlacementGroupsCoordinator.h"
#include "domain/Session.h"
#include "io/ProjectFile.h"
#include "transport/Transport.h"
#include "ui/UiLayoutSettingsStore.h"
#include "ui/WindowPlacementGroupStrip.h"
#include "ui/WindowScreenFit.h"

#include <juce_cryptography/juce_cryptography.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include <cstdio>

namespace
{
    int checks = 0;
    int failures = 0;

    void check(const bool ok, const char* what)
    {
        ++checks;
        if (!ok)
        {
            ++failures;
        }
        std::printf("[%s] %s\n", ok ? " ok " : "FAIL", what);
    }

    using Group = WindowPlacementGroupSet::Group;

    juce::File tempDir()
    {
        return juce::File::getSpecialLocation(juce::File::tempDirectory).getChildFile("dal-window-placement-groups-tests");
    }

    Group placement(const int x, const int y, const int w, const int h, const bool mixerOpen = false)
    {
        Group g;
        g.hasMainWindow = true;
        g.mainWindow.x = x;
        g.mainWindow.y = y;
        g.mainWindow.width = w;
        g.mainWindow.height = h;
        g.hasMixer = true;
        g.mixerOpen = mixerOpen;
        g.mixerHasBounds = true;
        g.mixerX = x + 40;
        g.mixerY = y + 40;
        g.mixerWidth = 900;
        g.mixerHeight = 600;
        g.hasMidiEditorWindow = true;
        g.midiEditorWindow.x = x + 100;
        g.midiEditorWindow.y = y + 100;
        g.midiEditorWindow.width = 1000;
        g.midiEditorWindow.height = 700;
        g.hasMidiEditorWorkspace = true;
        return g;
    }

    bool sameMain(const Group& a, const Group& b)
    {
        return a.hasMainWindow == b.hasMainWindow && a.mainWindow.x == b.mainWindow.x && a.mainWindow.y == b.mainWindow.y
               && a.mainWindow.width == b.mainWindow.width && a.mainWindow.height == b.mainWindow.height;
    }

    std::vector<int> numbersOf(const WindowPlacementGroupSet& s)
    {
        std::vector<int> out;
        for (const auto& g : s.groups())
        {
            out.push_back(g.number);
        }
        return out;
    }

    /// The displayed windows as the coordinator sees them, plus counters.
    struct FakeWindows
    {
        Group displayed = placement(0, 0, 1200, 800);
        int applied = 0;
        int dirty = 0;
        int changed = 0;
        Group lastApplied;

        WindowPlacementGroupsCoordinator::Callbacks callbacks()
        {
            return { [this] { return displayed; },
                     [this](const Group& g) {
                         ++applied;
                         lastApplied = g;
                         displayed = g; // a restore shows the group (screen fit is tested separately)
                     },
                     [this] { ++dirty; },
                     [this] { ++changed; } };
        }
    };

    /// The production explicit-save sequence of ProjectIoCoordinator: fetch groups (capture),
    /// write through Session::saveProjectToFile, and only on success fire onSuccessfulUserSave.
    bool explicitSave(WindowPlacementGroupsCoordinator& c, const juce::File& file, const bool simulateWriteFailure = false)
    {
        Session session;
        Transport transport;
        const auto groups = c.groupsForProjectSave(true);
        if (simulateWriteFailure)
        {
            return false; // write failed: the coordinator is never told about success
        }
        const juce::Result r = session.saveProjectToFile(transport, file, 48000.0, nullptr, {}, false, "1_4", std::nullopt,
                                                         std::nullopt, std::nullopt, std::nullopt, std::nullopt, groups);
        if (r.wasOk())
        {
            c.onSuccessfulExplicitSave();
        }
        return r.wasOk();
    }

    bool autosave(WindowPlacementGroupsCoordinator& c, const juce::File& file)
    {
        Session session;
        Transport transport;
        return session.saveProjectToFile(transport, file, 48000.0, nullptr, {}, false, "1_4", std::nullopt, std::nullopt,
                                         std::nullopt, std::nullopt, std::nullopt, c.groupsForProjectSave(false))
            .wasOk();
    }

    /// Open as the production load does: read, then let the coordinator pick the active group.
    bool openProject(WindowPlacementGroupsCoordinator& c, const juce::File& file, ProjectFileV1& loaded)
    {
        loaded = {};
        if (!readProjectFile(file, loaded).wasOk())
        {
            return false;
        }
        c.selectForLoadedProject(loaded);
        return true;
    }

    // --- model ---------------------------------------------------------------------------------
    void testModel()
    {
        WindowPlacementGroupSet s;
        check(s.groups().size() == 1 && s.activeNumber() == 1, "model: a new set has exactly group 1, active");
        check(!s.select(1), "model: selecting the active group does nothing");
        check(s.create(placement(10, 10, 800, 600)) == 2 && s.activeNumber() == 2, "model: + gives 2 and selects it");
        check(s.create(placement(20, 20, 800, 600)) == 3, "model: next is 3");
        check(s.remove(2).removed && numbersOf(s) == std::vector<int>({ 1, 3 }), "model: deleting 2 keeps 1 and 3 (no renumbering)");
        check(s.create(placement(30, 30, 800, 600)) == 4, "model: a new group after a gap gets max + 1 = 4");
        check(s.activeNumber() == 4, "model: exactly one active group (4)");
        const auto r = s.remove(4);
        check(r.removed && r.activeChanged && s.activeNumber() == 1, "model: deleting the active group selects the first remaining");
        const auto inactive = s.remove(3);
        check(inactive.removed && !inactive.activeChanged && s.activeNumber() == 1, "model: deleting an inactive group changes nothing else");
        check(!s.remove(1).removed && s.groups().size() == 1, "model: the last group cannot be deleted");
        check(s.rename(1, "  Niclas  ") && s.find(1)->name == "Niclas" && s.find(1)->number == 1,
              "model: rename trims and keeps the number");
        check(!s.rename(1, "Niclas"), "model: an unchanged name is no change");
        check(s.rename(1, "") && s.find(1)->name.isEmpty(), "model: an empty name clears it");
    }

    // --- coordinator: switch, create, rename, delete, dirty ---------------------------------------
    void testCoordinatorOperations()
    {
        const juce::File settingsFile = tempDir().getChildFile("ops-ui-layout.xml");
        (void) settingsFile.deleteFile();
        UiLayoutSettingsStore store(settingsFile);
        FakeWindows w;
        WindowPlacementGroupsCoordinator c(store, w.callbacks());
        c.resetForNewProject();
        check(c.groups().groups().size() == 1 && sameMain(c.groups().active(), w.displayed),
              "coordinator: a new project has group 1 holding the displayed windows");
        check(w.dirty == 0, "coordinator: a new project's group 1 is not a change");

        w.displayed = placement(500, 300, 900, 700);
        const int two = c.createGroupFromDisplayed();
        check(two == 2 && c.groups().activeNumber() == 2 && sameMain(c.groups().active(), placement(500, 300, 900, 700)),
              "coordinator: + captures the displayed windows into group 2 and selects it");
        check(w.dirty == 1, "coordinator: + marks the project dirty");

        w.displayed = placement(600, 400, 950, 720); // a move after creating 2 (displayed only)
        const int dirtyBefore = w.dirty;
        check(c.selectGroup(1) && w.applied == 1 && sameMain(w.lastApplied, c.groups().active()),
              "coordinator: clicking group 1 restores group 1");
        check(sameMain(*c.groups().find(2), placement(500, 300, 900, 700)),
              "coordinator: switching away does not save the group being left");
        check(w.dirty == dirtyBefore, "coordinator: switching is not a project change");
        check(!c.selectGroup(1) && w.applied == 1, "coordinator: clicking the selected group does nothing");
        for (int i = 0; i < 5; ++i)
        {
            (void) c.selectGroup(2);
            (void) c.selectGroup(1);
        }
        check(w.applied == 11 && c.groups().groups().size() == 2, "coordinator: repeated switching restores each time, no new groups");

        check(c.renameGroup(2, "Laptop") && w.dirty == dirtyBefore + 1, "coordinator: rename marks dirty");
        const auto items = c.stripItems();
        check(items.size() == 2 && items[1].number == 2 && items[1].name == "Laptop" && items[0].active && !items[1].active,
              "coordinator: the strip sees numbers, names and the one active group");

        const int appliedBefore = w.applied;
        const auto removedInactive = c.deleteGroup(2);
        check(removedInactive.removed && w.applied == appliedBefore && c.groups().activeNumber() == 1,
              "coordinator: deleting an inactive group leaves the windows alone");
        check(!c.deleteGroup(1).removed && c.groups().groups().size() == 1, "coordinator: the last group cannot be deleted");
        const int three = c.createGroupFromDisplayed();
        check(three == 2, "coordinator: numbering continues from the largest existing number (2 again after 2 was deleted)");
        (void) c.selectGroup(1);
        (void) c.selectGroup(2);
        const auto removedActive = c.deleteGroup(2);
        check(removedActive.removed && removedActive.activeChanged && c.groups().activeNumber() == 1
                  && sameMain(w.lastApplied, *c.groups().find(1)),
              "coordinator: deleting the active group restores the first remaining group");
        check(!settingsFile.existsAsFile(), "coordinator: group operations never write the local settings");
    }

    // --- save / autosave / failed save / preference -----------------------------------------------
    void testSavePaths()
    {
        const juce::File dir = tempDir().getChildFile("save");
        (void) dir.deleteRecursively();
        (void) dir.createDirectory();
        const juce::File settingsFile = dir.getChildFile("ui-layout.xml");
        UiLayoutSettingsStore store(settingsFile);
        FakeWindows w;
        WindowPlacementGroupsCoordinator c(store, w.callbacks());
        w.displayed = placement(0, 0, 2400, 1300);
        c.resetForNewProject();
        w.displayed = placement(0, 0, 1300, 700);
        (void) c.createGroupFromDisplayed(); // group 2 active
        const juce::File project = dir.getChildFile("song.dalproj");

        // Displayed state changes after creating group 2; a FAILED save must not capture it.
        w.displayed = placement(10, 10, 1280, 690);
        check(!explicitSave(c, project, true), "save: simulated failed write");
        check(sameMain(*c.groups().find(2), placement(0, 0, 1300, 700)), "save: a failed save leaves the active group as stored");
        check(!store.getPreferredWindowPlacementGroup().has_value() && !settingsFile.existsAsFile(),
              "save: a failed save does not change the local preference");

        // Autosave keeps the explicit operations, never captures, never touches the preference.
        (void) c.renameGroup(2, "Conny");
        const juce::File autosaveFile = dir.getChildFile("song_autosave.dalproj");
        check(autosave(c, autosaveFile), "save: autosave written");
        ProjectFileV1 autoRead;
        check(readProjectFile(autosaveFile, autoRead).wasOk() && autoRead.windowPlacementGroups.size() == 2
                  && autoRead.windowPlacementGroups[1].name == "Conny"
                  && autoRead.windowPlacementGroups[1].mainWindow.width == 1300,
              "save: autosave stores the groups as they are (rename kept, displayed move not captured)");
        check(!settingsFile.existsAsFile(), "save: autosave does not change the local preference");

        check(explicitSave(c, project), "save: explicit Save succeeds");
        check(c.groups().find(2)->mainWindow.width == 1280 && sameMain(*c.groups().find(1), placement(0, 0, 2400, 1300)),
              "save: explicit Save captures the displayed windows into the ACTIVE group only");
        UiLayoutSettingsStore reread(settingsFile);
        reread.loadFromFile();
        check(reread.getPreferredWindowPlacementGroup() == std::optional<int>(2),
              "save: a successful explicit Save writes the active number as local preference");
        check(!c.hasPendingExplicitCapture(), "save: nothing left pending after success");
        ProjectFileV1 read;
        check(readProjectFile(project, read).wasOk() && read.windowPlacementGroups.size() == 2
                  && read.windowPlacementGroups[0].number == 1 && read.windowPlacementGroups[1].number == 2
                  && read.windowPlacementGroups[1].name == "Conny" && read.windowPlacementGroups[1].mainWindow.width == 1280
                  && read.windowPlacementGroups[0].mainWindow.width == 2400,
              "save: groups, numbers, names and placements round trip through the project file");
        check(read.version == ProjectFileV1::kCurrentVersion, "save: the format version stays the same");

        // Save As to a second file behaves the same (same callback sequence).
        w.displayed = placement(5, 5, 1100, 650);
        const juce::File saveAs = dir.getChildFile("song-copy.dalproj");
        check(explicitSave(c, saveAs) && c.groups().find(2)->mainWindow.width == 1100, "save: Save As captures the active group too");

        // A pending capture of a group deleted before the outcome is dropped.
        (void) c.groupsForProjectSave(true);
        (void) c.selectGroup(1);
        (void) c.deleteGroup(2);
        c.onSuccessfulExplicitSave();
        check(c.groups().groups().size() == 1 && store.getPreferredWindowPlacementGroup() == std::optional<int>(2),
              "save: a pending capture of a deleted group is dropped safely");
    }

    // --- two machines, two projects, legacy, fallback ----------------------------------------------
    void testMachinesAndProjects()
    {
        const juce::File dir = tempDir().getChildFile("machines");
        (void) dir.deleteRecursively();
        (void) dir.createDirectory();
        const juce::File niclasSettings = dir.getChildFile("niclas").getChildFile("ui-layout.xml");
        const juce::File connySettings = dir.getChildFile("conny").getChildFile("ui-layout.xml");
        UiLayoutSettingsStore niclas(niclasSettings);
        UiLayoutSettingsStore conny(connySettings);
        FakeWindows nw;
        FakeWindows cw;
        WindowPlacementGroupsCoordinator nc(niclas, nw.callbacks());
        WindowPlacementGroupsCoordinator cc(conny, cw.callbacks());

        // Niclas makes project P on big screens and saves (group 1, preference 1 on HIS machine).
        const juce::File projectP = dir.getChildFile("P.dalproj");
        nw.displayed = placement(-2560, 0, 2500, 1380, true);
        nc.resetForNewProject();
        check(explicitSave(nc, projectP), "machines: Niclas saves P");

        // Conny opens P: no preference yet -> first group; the preference stays absent.
        ProjectFileV1 loaded;
        check(openProject(cc, projectP, loaded) && cc.groups().activeNumber() == 1, "machines: Conny without a preference opens group 1");
        check(loaded.hasMainWindowBounds && loaded.mainWindowBounds.width == 2500,
              "machines: the active group's placement is handed to the window restore (unclamped)");
        check(!conny.getPreferredWindowPlacementGroup().has_value() && !connySettings.existsAsFile(),
              "machines: opening never writes the preference");
        // Conny's laptop shows a fitted layout; he captures it with + and saves.
        cw.displayed = placement(0, 0, 1350, 690, true);
        check(cc.createGroupFromDisplayed() == 2, "machines: Conny + -> group 2");
        check(explicitSave(cc, projectP), "machines: Conny saves P");
        ProjectFileV1 afterConny;
        check(readProjectFile(projectP, afterConny).wasOk() && afterConny.windowPlacementGroups.size() == 2
                  && afterConny.windowPlacementGroups[0].mainWindow.width == 2500 && afterConny.windowPlacementGroups[0].mainWindow.x == -2560,
              "machines: Niclas's group 1 is untouched by Conny's work");
        conny.loadFromFile();
        check(conny.getPreferredWindowPlacementGroup() == std::optional<int>(2), "machines: Conny's machine now prefers 2");
        niclas.loadFromFile();
        check(niclas.getPreferredWindowPlacementGroup() == std::optional<int>(1), "machines: Niclas's machine still prefers 1");

        // Both reopen the same file and each gets his own group.
        ProjectFileV1 nl;
        ProjectFileV1 cl;
        check(openProject(nc, projectP, nl) && nc.groups().activeNumber() == 1 && nl.mainWindowBounds.width == 2500,
              "machines: Niclas reopens P with group 1");
        check(openProject(cc, projectP, cl) && cc.groups().activeNumber() == 2 && cl.mainWindowBounds.width == 1350,
              "machines: Conny reopens P with group 2");

        // Project Q has a different placement under the same number 2.
        const juce::File projectQ = dir.getChildFile("Q.dalproj");
        cw.displayed = placement(0, 0, 1200, 640);
        cc.resetForNewProject();
        cw.displayed = placement(50, 30, 1000, 600);
        (void) cc.createGroupFromDisplayed();
        check(explicitSave(cc, projectQ), "machines: Conny saves Q");
        ProjectFileV1 ql;
        check(openProject(cc, projectQ, ql) && cc.groups().activeNumber() == 2 && ql.mainWindowBounds.width == 1000 && ql.mainWindowBounds.x == 50,
              "machines: same number, different project -> that project's own placement");
        ProjectFileV1 pl;
        check(openProject(cc, projectP, pl) && pl.mainWindowBounds.width == 1350, "machines: P's group 2 is still P's own");

        // Niclas's machine prefers 7 (from another project): fallback to the first group, 7 kept.
        niclas.setPreferredWindowPlacementGroup(7);
        niclas.save();
        ProjectFileV1 fallback;
        check(openProject(nc, projectP, fallback) && nc.groups().activeNumber() == 1, "machines: a missing preferred number falls back to the first group");
        UiLayoutSettingsStore niclasReread(niclasSettings);
        niclasReread.loadFromFile();
        check(niclasReread.getPreferredWindowPlacementGroup() == std::optional<int>(7), "machines: the fallback does not overwrite the preference");
        check(nw.dirty == 0, "machines: opening never marks the project dirty");

        // Legacy project (no groups): group 1 from the legacy window objects; the file is not written.
        const juce::File legacy = dir.getChildFile("legacy.dalproj");
        {
            Session session;
            Transport transport;
            ProjectFileMainWindowBoundsV1 mainB;
            mainB.x = 100;
            mainB.y = 80;
            mainB.width = 1500;
            mainB.height = 900;
            mainB.followPlayhead = false;
            ProjectFileMixerWindowV1 mx;
            mx.open = true;
            mx.hasBounds = true;
            mx.x = 300;
            mx.y = 200;
            mx.width = 800;
            mx.height = 500;
            mx.sections = { { "sends", false } };
            check(session.saveProjectToFile(transport, legacy, 48000.0, nullptr, {}, false, "1_4", mainB, std::nullopt,
                                            std::nullopt, std::nullopt, mx)
                      .wasOk(),
                  "legacy: a project without groups is written");
        }
        const juce::String hashBefore = juce::SHA256(legacy).toHexString();
        ProjectFileV1 legacyLoaded;
        check(openProject(nc, legacy, legacyLoaded) && nc.groups().groups().size() == 1 && nc.groups().activeNumber() == 1,
              "legacy: opens with group 1");
        const Group& g1 = nc.groups().active();
        check(g1.hasMainWindow && g1.mainWindow.width == 1500 && g1.hasMixer && g1.mixerOpen && g1.mixerWidth == 800,
              "legacy: group 1 holds the saved main window and mixer");
        check(g1.hasMidiEditorWorkspace && !g1.midiEditorWorkspace.open, "legacy: no saved editor -> group 1 has the editor closed");
        check(!legacyLoaded.mainWindowBounds.followPlayhead && legacyLoaded.mixerWindow.sections.size() == 1,
              "legacy: Follow and the mixer sections (project settings) are kept");
        check(juce::SHA256(legacy).toHexString() == hashBefore, "legacy: opening does not rewrite the project file");
    }

    // --- screen fit (pure) -------------------------------------------------------------------------
    void testPureFit()
    {
        using namespace window_screen_fit;
        const juce::BorderSize<int> frame(31, 8, 8, 8);
        const std::vector<juce::Rectangle<int>> laptop { { 0, 0, 1366, 720 } }; // 1366x768 minus taskbar
        const auto inside = [&frame](const FitResult& r, const juce::Rectangle<int>& area) {
            return area.contains(frame.addedTo(r.clientBounds));
        };

        // Large screen layout -> laptop: moved and shrunk, title bar and borders inside.
        const FitResult big = fitClientBounds({ 200, 150, 2400, 1300 }, frame, laptop, 0, 320, 240, true);
        check(big.shrunk && inside(big, laptop[0]), "fit: a large-screen window shrinks and moves inside the laptop work area");
        check(frame.addedTo(big.clientBounds).getY() >= 0, "fit: the title bar is on screen");

        // Already fitting: unchanged.
        const FitResult ok = fitClientBounds({ 100, 100, 800, 500 }, frame, laptop, 0, 320, 240, true);
        check(!ok.moved && !ok.shrunk && ok.clientBounds == juce::Rectangle<int>(100, 100, 800, 500),
              "fit: a window that fits is left exactly as stored");

        // Saved on a second screen that is disconnected now: centred on the primary.
        const FitResult gone = fitClientBounds({ 3000, 200, 900, 600 }, frame, laptop, 0, 320, 240, true);
        check(inside(gone, laptop[0]) && std::abs(gone.clientBounds.getCentreX() - 683) < 20,
              "fit: a window from a disconnected screen is centred on the primary screen");

        // Two screens, the left one at negative coordinates, taskbar only on the primary.
        const std::vector<juce::Rectangle<int>> two { { 0, 0, 1920, 1032 }, { -2560, 0, 2560, 1440 } };
        const FitResult left = fitClientBounds({ -2500, 50, 2000, 1200 }, frame, two, 0, 320, 240, true);
        check(left.clientBounds == juce::Rectangle<int>(-2500, 50, 2000, 1200), "fit: a window on a connected left screen stays there");
        const FitResult straddle = fitClientBounds({ -300, 900, 1200, 400 }, frame, two, 0, 320, 240, true);
        check(inside(straddle, two[0]) || inside(straddle, two[1]), "fit: a window across two screens lands on one of them");

        // DPI: a 1920x1080 laptop at 150% has a 1280x688 logical work area.
        const std::vector<juce::Rectangle<int>> scaled { { 0, 0, 1280, 688 } };
        const FitResult dpi = fitClientBounds({ 0, 0, 1900, 1000 }, frame, scaled, 0, 480, 320, true);
        check(inside(dpi, scaled[0]) && dpi.clientBounds.getWidth() >= 480, "fit: logical (DPI-scaled) work areas are respected");

        // Fixed-size plugin editor larger than the screen: never resized, title bar at the top-left.
        const FitResult fixed = fitClientBounds({ 300, -200, 1600, 900 }, frame, laptop, 0, 1, 1, false);
        check(!fixed.shrunk && fixed.largerThanWorkArea && fixed.clientBounds.getWidth() == 1600
                  && frame.addedTo(fixed.clientBounds).getTopLeft() == juce::Point<int>(0, 0),
              "fit: a fixed-size editor larger than the screen keeps its size with the title bar reachable");

        // Minimum size larger than a tiny work area (DAL's own resizable windows): the minimum is
        // capped to the work area so the whole frame - title bar and every resize border - is on
        // screen; the caller lowers the window's minimum to `effectiveMinimum`.
        const std::vector<juce::Rectangle<int>> tiny { { 0, 0, 400, 300 } };
        const FitResult min = fitClientBounds({ 50, 50, 900, 700 }, frame, tiny, 0, 480, 320, true);
        check(min.minimumCapped && inside(min, tiny[0]) && !min.largerThanWorkArea
                  && min.effectiveMinimum == juce::Point<int>(200 - 16, 150 - 39)
                  && min.clientBounds.getWidth() == 400 - 16,
              "fit: a minimum larger than the work area is capped; the whole frame stays on screen");
        const FitResult normalMin = fitClientBounds({ 50, 50, 900, 700 }, frame, laptop, 0, 480, 320, true);
        check(!normalMin.minimumCapped && normalMin.effectiveMinimum == juce::Point<int>(480, 320),
              "fit: a minimum that fits is kept as it is");

        // Smallest supported laptop: the main window, mixer and MIDI editor minimums all fit.
        const std::vector<juce::Rectangle<int>> small { { 0, 0, 1093, 566 } }; // 1366x768 @125% minus taskbar
        struct MinCase
        {
            int w;
            int h;
            const char* what;
        };
        const MinCase cases[] = { { 320, 240, "main window" }, { 480, 320, "mixer" }, { 400, 300, "MIDI editor" } };
        for (const MinCase& mc : cases)
        {
            const FitResult r = fitClientBounds({ 0, 0, 3000, 2000 }, frame, small, 0, mc.w, mc.h, true);
            check(inside(r, small[0]), (juce::String("fit: the ") + mc.what + " fits a small laptop work area").toRawUTF8());
        }
    }

    // --- real window: clamp is display-only; "+" -> Save keeps the large group --------------------
    struct TestDocWindow final : juce::DocumentWindow
    {
        TestDocWindow()
            : DocumentWindow("placement test", juce::Colours::black, DocumentWindow::allButtons, false)
        {
            setUsingNativeTitleBar(true);
            setResizable(true, false);
            setResizeLimits(320, 240, 10000, 10000);
            setBounds(0, 0, 800, 600);
        }
    };

    void testClampDoesNotChangeStoredGroup()
    {
        const juce::File dir = tempDir().getChildFile("clamp");
        (void) dir.deleteRecursively();
        (void) dir.createDirectory();
        UiLayoutSettingsStore store(dir.getChildFile("ui-layout.xml"));
        TestDocWindow window;
        WindowPlacementGroupsCoordinator c(
            store,
            WindowPlacementGroupsCoordinator::Callbacks{
                [&window] {
                    Group g;
                    if (const auto b = captureProjectWindowBoundsForProjectSave(window))
                    {
                        g.hasMainWindow = true;
                        g.mainWindow = *b;
                    }
                    return g;
                },
                [&window](const Group& g) {
                    if (g.hasMainWindow)
                    {
                        (void) applyProjectWindowBoundsClamped(window, g.mainWindow);
                    }
                },
                [] {},
                [] {} });

        // A project saved on far larger screens than any here (8000x5000 at x=20000).
        ProjectFileV1 loaded;
        Group huge;
        huge.number = 1;
        huge.hasMainWindow = true;
        huge.mainWindow.x = 20000;
        huge.mainWindow.y = 100;
        huge.mainWindow.width = 8000;
        huge.mainWindow.height = 5000;
        loaded.windowPlacementGroups.push_back(huge);
        c.selectForLoadedProject(loaded);
        (void) applyProjectWindowBoundsClamped(window, loaded.mainWindowBounds); // the production load restore

        int primary = 0;
        const auto areas = window_screen_fit::currentWorkAreas(primary);
        const juce::Rectangle<int> outer = window_screen_fit::frameFor(window).addedTo(window.getBounds());
        bool onAScreen = false;
        for (const auto& a : areas)
        {
            onAScreen = onAScreen || a.contains(outer);
        }
        check(!areas.empty() && onAScreen, "clamp: the restored window (frame included) lies inside a real screen's work area");
        check(window.getWidth() < 8000, "clamp: the window was shrunk for display");
        check(c.groups().active().mainWindow.width == 8000 && c.groups().active().mainWindow.x == 20000,
              "clamp: the stored group keeps the original large placement");

        // Conny: + captures the fitted placement into group 2, adjusts, saves.
        check(c.createGroupFromDisplayed() == 2, "clamp: + -> group 2");
        check(c.groups().find(2)->mainWindow.width == window.getWidth(), "clamp: group 2 holds the fitted placement");
        window.setBounds(window.getX(), window.getY(), juce::jmax(320, window.getWidth() - 50), window.getHeight());
        check(explicitSave(c, dir.getChildFile("conny.dalproj")), "clamp: Save");
        ProjectFileV1 read;
        check(readProjectFile(dir.getChildFile("conny.dalproj"), read).wasOk() && read.windowPlacementGroups.size() == 2
                  && read.windowPlacementGroups[0].mainWindow.width == 8000 && read.windowPlacementGroups[0].mainWindow.x == 20000
                  && read.windowPlacementGroups[1].mainWindow.width == window.getWidth(),
              "clamp: fit -> + -> Save keeps the original large group 1 and stores the adjusted group 2");

        // Switching back to group 1 fits again, group 1 still unchanged.
        check(c.selectGroup(1) && c.groups().active().mainWindow.width == 8000, "clamp: switching back fits again without storing the fit");
    }


    // --- real native window: the peer's actual frame, minimum larger than the work area ------------
    struct DesktopTestWindow final : juce::DocumentWindow
    {
        DesktopTestWindow()
            : DocumentWindow("placement frame test", juce::Colours::black, DocumentWindow::allButtons, true)
        {
            setUsingNativeTitleBar(true);
            setResizable(true, false);
            setResizeLimits(320, 240, 10000, 10000);
            setBounds(100, 100, 800, 600); // on the desktop, never made visible
        }
    };

    void testRealFrameAndMinimum()
    {
        DesktopTestWindow window;
        auto* peer = window.getPeer();
        const auto actual = peer != nullptr ? peer->getFrameSizeIfPresent() : juce::ComponentPeer::OptionalBorderSize{};
        check(peer != nullptr && static_cast<bool>(actual) && actual->getTop() > 0,
              "frame: the created native window reports its real frame (title bar height > 0)");
        if (static_cast<bool>(actual))
        {
            std::printf("       real frame t/l/b/r = %d/%d/%d/%d (estimate 31/8/8/8)\n", actual->getTop(), actual->getLeft(),
                        actual->getBottom(), actual->getRight());
            check(window_screen_fit::frameFor(window) == *actual, "frame: the fit uses the real frame once the window exists");
        }
        int primary = 0;
        const auto areas = window_screen_fit::currentWorkAreas(primary);
        const auto onOneScreen = [&] {
            const juce::Rectangle<int> outer = window_screen_fit::frameFor(window).addedTo(window.getBounds());
            for (const auto& a : areas)
            {
                if (a.contains(outer))
                {
                    return true;
                }
            }
            return false;
        };

        ProjectFileMainWindowBoundsV1 huge;
        huge.x = 15000;
        huge.y = -3000;
        huge.width = 9000;
        huge.height = 6000;
        (void) applyProjectWindowBoundsClamped(window, huge);
        check(onOneScreen(), "frame: a huge saved placement is fitted with the real frame inside one work area");

        // A minimum larger than any screen here (e.g. a wide MIDI editor toolbar on a laptop).
        juce::Rectangle<int> largest;
        for (const auto& a : areas)
        {
            largest = largest.getUnion(juce::Rectangle<int>(0, 0, a.getWidth(), a.getHeight()));
        }
        window.setResizeLimits(largest.getWidth() + 400, largest.getHeight() + 400, 20000, 20000);
        ProjectFileMainWindowBoundsV1 saved;
        saved.x = 0;
        saved.y = 0;
        saved.width = largest.getWidth() + 600;
        saved.height = largest.getHeight() + 600;
        (void) applyProjectWindowBoundsClamped(window, saved);
        check(onOneScreen(), "frame: with a minimum larger than the screen, the whole frame (title bar, borders) stays on screen");
        auto* c = window.getConstrainer();
        check(c != nullptr && c->getMinimumWidth() <= window.getWidth() && c->getMinimumHeight() <= window.getHeight(),
              "frame: the window's minimum is lowered to what fits, so it can still be resized");
        juce::Rectangle<int> b = window.getBounds();
        c->setBoundsForComponent(&window, b.withSize(b.getWidth() - 50, b.getHeight() - 50), false, false, true, true);
        check(window.getWidth() == b.getWidth() - 50 && onOneScreen(), "frame: a user resize (smaller) is accepted and stays on screen");
    }

    // --- strip geometry ------------------------------------------------------------------------------
    void testStripGeometry()
    {
        WindowPlacementGroupStrip strip;
        std::vector<WindowPlacementGroupStrip::Item> items { { 1, "Niclas", false }, { 2, "Conny laptop", true }, { 5, {}, false } };
        strip.itemsProvider = [&items] { return items; };
        const auto allInside = [&strip] {
            const auto layout = strip.currentLayout();
            for (size_t i = 0; i < layout.cells.size(); ++i)
            {
                if (!strip.getLocalBounds().contains(layout.cells[i].bounds))
                {
                    return false;
                }
                for (size_t j = i + 1; j < layout.cells.size(); ++j)
                {
                    if (layout.cells[i].bounds.intersects(layout.cells[j].bounds))
                    {
                        return false;
                    }
                }
            }
            return true;
        };
        strip.setSize(strip.preferredWidth(), 28);
        auto layout = strip.currentLayout();
        check(layout.caption && layout.names && !layout.compact && layout.cells.size() == 4 && allInside(),
              "strip: full width shows caption, numbered names and +");
        check(layout.cells[1].label == "2 Conny laptop" && layout.cells[1].active && layout.cells[3].kind == WindowPlacementGroupStrip::CellKind::plus,
              "strip: the number stays visible before the name; + is last");
        strip.setSize(4 * 22 + 3 * 4, 28);
        layout = strip.currentLayout();
        check(!layout.caption && !layout.names && !layout.compact && allInside() && layout.cells[0].label == "1",
              "strip: narrow -> numbers only (names stay in tooltip / menu)");
        strip.setSize(WindowPlacementGroupStrip::minimumWidth(), 28);
        layout = strip.currentLayout();
        check(layout.compact && layout.cells.size() == 3 && layout.cells[0].number == 2 && allInside()
                  && !strip.overflowButtonBounds().isEmpty() && !strip.plusButtonBounds().isEmpty(),
              "strip: very narrow -> active group, ... and +, all inside");
        strip.setSize(30, 28);
        check(allInside(), "strip: narrower than its compact form never paints outside its bounds");
        check(WindowPlacementGroupStrip::describeGroup(2, "Conny") == "Placement group 2 - Conny", "strip: ASCII description with number");
    }
} // namespace

int main(int, char**)
{
    juce::ScopedJuceInitialiser_GUI gui;
    (void) tempDir().createDirectory();
    testModel();
    testCoordinatorOperations();
    testSavePaths();
    testMachinesAndProjects();
    testPureFit();
    testClampDoesNotChangeStoredGroup();
    testRealFrameAndMinimum();
    testStripGeometry();
    std::printf("\n%d checks, %d failure(s)\n", checks, failures);
    (void) tempDir().deleteRecursively();
    return failures == 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Link seams — `Session.cpp` references these plugin / instrument entry points; this harness never
// hosts a plug-in or an instrument, so the stubs are never executed.
// ---------------------------------------------------------------------------
#include "instruments/InstrumentTrackController.h"
#include "plugins/PluginInsertHost.h"

PluginTrackChain PluginInsertHost::exportChain(TrackId) const { jassertfalse; return {}; }
void PluginInsertHost::importChain(TrackId, const PluginTrackChain&) { jassertfalse; }
void PluginInsertHost::removeAllPlugins() noexcept { jassertfalse; }
ProjectFileExperimentalInstrumentTrackV1
InstrumentTrackController::buildExperimentalInstrumentProjectBlock() const
{
    jassertfalse;
    return {};
}
