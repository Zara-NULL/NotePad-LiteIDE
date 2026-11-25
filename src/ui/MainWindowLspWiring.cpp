// SPDX-License-Identifier: MIT
// v1.4.0 (BR-73): MainWindow-side wiring for the LSP status/config panel.
// Owned by the lsp work package - replace the stub bodies as needed, but keep the
// method signatures declared in MainWindow.hpp.
#include "ui/MainWindow.hpp"

#include "ui/LspPanel.hpp"

namespace npide::ui {

void MainWindow::openLspStatusPanel() {
    if (!lspPanel_) lspPanel_ = std::make_unique<LspPanel>(this);
    // T2.3 / BR-73: the panel lives in the UI layer but needs the LspManager
    // (status snapshot, addManualServer, restart, resetCircuit). UiServices is a
    // private MainWindow member, so the binding happens here in a MainWindow
    // member function - no extra accessor on MainWindow.hpp is required.
    lspPanel_->bindServices(services_, &theme_);
    lspPanel_->show();
    invalidateAll();
}

}  // namespace npide::ui
