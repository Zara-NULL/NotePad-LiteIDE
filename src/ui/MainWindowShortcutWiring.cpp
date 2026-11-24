// SPDX-License-Identifier: MIT
// v1.3.0 (BR-59 / UX-R8-03) MainWindow-side wiring for the configurable
// keyboard shortcut system.
//
//   * applyKeybindingOverrides(): called once after
//     CommandController::installDefaultShortcuts() during MainWindow setup. It
//     applies the persisted "keybindings" overrides from AppSettings and is a
//     cheap no-op (one empty() check) when no overrides exist.
//   * openShortcutMapDialog(): invoked by the Help menu / F1 card; it shows the
//     interactive shortcut map and, when the user changed bindings, persists
//     them through the existing saveSettings() guard (dirty/invalid config is
//     never clobbered), refreshes the menu accelerator text and repaints.
#include "ui/MainWindow.hpp"

#include "ui/ShortcutMapDialog.hpp"

namespace npide::ui {

void MainWindow::applyKeybindingOverrides() {
    if (services_ == nullptr) return;
    // Zero overhead for the common case: no persisted overrides.
    if (services_->settings.keybindings.empty()) return;
    commands_.installOverrides(services_->settings.keybindings);
}

void MainWindow::openShortcutMapDialog() {
    if (!shortcutDialog_) {
        shortcutDialog_ = std::make_unique<ShortcutMapDialog>(this);
    }
    // Re-inject each time: the ThemeManager / FontManager singletons live for
    // the whole MainWindow lifetime, and reading them here keeps the dialog in
    // sync with the currently active theme.
    shortcutDialog_->setVisuals(&fonts_, &theme_, &icons_);
    shortcutDialog_->setCommands(&commands_);
    shortcutDialog_->clearBindingsChanged();
    shortcutDialog_->show();
    if (!shortcutDialog_->bindingsChanged()) return;

    // Persist only the minimal diff against the built-in defaults so future
    // default-table changes are not frozen by an old config.
    services_->settings.keybindings = commands_.exportOverrides();
    if (configReloadFailed_) {
        // Same guard as every other save path: an invalid config.json that the
        // user is editing in the editor must never be overwritten.
        setTransientMessage("config.json 无效：快捷键仅在本次会话生效");
    } else {
        saveSettings();
        setTransientMessage("快捷键已更新并保存");
    }
    // Menu accelerator texts are rebuilt from CommandController::shortcutText().
    buildMenus();
    relayoutAndPaint();
}

}  // namespace npide::ui
