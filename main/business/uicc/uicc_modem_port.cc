#include "business/uicc/uicc_modem_port.h"

#include "boards/common/board/dual_network_board.h"
#include "boards/common/board/nt26_board.h"

namespace uicc {

Nt26Board* CurrentCellularBoard() {
    auto& board = Board::GetInstance();
    auto* dual = dynamic_cast<DualNetworkBoard*>(&board);
    return dynamic_cast<Nt26Board*>(dual ? &dual->GetCurrentBoard() : &board);
}

bool ModemAtPort::Exec(const std::string& command, std::string& response, uint32_t timeout_ms) {
    response.clear();
    last_ = board_.SendAtCommandCollectUntil(command, response, timeout_ms, "OK\r\n", true);
    if (last_ == ESP_ERR_INVALID_STATE) {
        modem_gone_ = true;
    }
    return last_ == ESP_OK;
}

}  // namespace uicc
