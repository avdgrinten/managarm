#include <nic/freebsd-e1000/common.hpp>

async::detached E1000Nic::processIrqs() {
	co_await _device.enableBusIrq();

	// TODO: The kick here should not be required.
	HEL_CHECK(helAcknowledgeIrq(_irq.getHandle(), kHelAckKick, 0));

	uint64_t sequence = 0;
	while(true) {
		auto await = co_await helix_ng::awaitEvent(_irq, sequence);
		HEL_CHECK(await.error());
		sequence = await.sequence();

		auto status = E1000_READ_REG(&_hw, E1000_ICR);
		HEL_CHECK(helAcknowledgeIrq(_irq.getHandle(), kHelAckAcknowledge, sequence));

		if(status & E1000_ICR_LSC) {
			// Flow control is resolved with the link partner once autonegotiation completes.
			_hw.mac.get_link_status = true;
			e1000_check_for_link(&_hw);

			bool linkUp = E1000_READ_REG(&_hw, E1000_STATUS) & E1000_STATUS_LU;
			printf("e1000: link %s\n", linkUp ? "up" : "down");
			_linkUp = linkUp;
			// Senders that wait for a free descriptor drop their frames if the link went down.
			_txDoneEvent.raise();
			status &= ~E1000_ICR_LSC;
		}

		// send() may be waiting for a free TX descriptor.
		if(status & (E1000_ICR_TXQE | E1000_ICR_TXDW)) {
			_txDoneEvent.raise();
			status &= ~(E1000_ICR_TXQE | E1000_ICR_TXDW);
		}

		if(status & E1000_ICR_RXT0) {
			if(e1000_log_trace)
				printf("e1000: handling packet RX irq\n");
			while(eth_rx_pop());
			status &= ~E1000_ICR_RXT0;
		}

		status &= ~E1000_ICR_INT_ASSERTED;

		if(status && e1000_log_debug)
			printf("e1000: unhandled IRQ status 0x%08x\n", status);
	}

	co_return;
}
