#include <arch/bit.hpp>
#include <core/bpf.hpp>
#include <optional>

bool Bpf::validate() {
	if (prog_.empty())
		return false;

	for(size_t pc = 0; pc < prog_.size(); pc++) {
		auto inst = prog_[pc];

		// exhaustive switch to cover all Op values to make omissions a compile-time error
		// as we use -Werror=switch
		switch(Op(inst.code)) {
			case Op::JMP_JEQ_K:
			// case Op::JMP_JEQ_X:
			// case Op::JMP_JGE_K:
			// case Op::JMP_JGE_X:
			// case Op::JMP_JGT_K:
			// case Op::JMP_JGT_X:
			case Op::JMP_JSET_K:
			// case Op::JMP_JSET_X:
				if(pc + inst.jt + 1 >= prog_.size() || pc + inst.jf + 1 >= prog_.size())
					return false;
				continue;
			case Op::ALU_ADD_X:
			case Op::ALU_AND_K:
			case Op::ALU_MUL_K:
			case Op::LDX_W_IMM:
			case Op::LD_B_IND:
			case Op::LD_H_ABS:
			case Op::LD_H_IND:
			case Op::LD_W_ABS:
			case Op::LD_W_IND:
			case Op::MISC_TAX:
			case Op::MISC_TXA:
			case Op::RET_A:
			case Op::RET_K:
			case Op::NEG:
				continue;
		}

		// unrecognized instruction
		return false;
	}

	Op last = Op(prog_.back().code);
	if(last != Op::RET_K && last != Op::RET_A)
		return false;

	return true;
}

uint32_t Bpf::run(arch::dma_buffer_view buffer) {
	size_t pc = 0;

	auto bpf_log_op = [&pc, this](const char *format, auto ...args) {
		if(logBpfOps) {
			printf("\t[%.2zu/%.2zu] ", pc, prog_.size() - 1);
			printf(format, args...);
			puts("");
		}
	};

	for(pc = 0; pc < prog_.size(); pc++) {
		auto inst = prog_[pc];

		// Like Linux, an out-of-bounds load makes the filter drop the packet (i.e., return 0).
		auto load = [&buffer]<typename T>(size_t offset) -> std::optional<T> {
			if(offset + sizeof(T) > buffer.size())
				return std::nullopt;
			return arch::convert_endian<arch::endian::big>(*reinterpret_cast<T *>(buffer.subview(offset, sizeof(T)).data()));
		};

		// exhaustive switch to cover all Op values to make omissions a compile-time error
		// as we use -Werror=switch
		switch(Op(inst.code)) {
			case Op::ALU_ADD_X: {
				bpf_log_op("A (0x%x) += X (0x%x) = 0x%x", A, X, A * X);
				A += X;
				break;
			}
			case Op::ALU_AND_K: {
				bpf_log_op("A (0x%x) &= k (0x%x) = 0x%x", A, inst.k, A & inst.k);
				A &= inst.k;
				break;
			}
			case Op::ALU_MUL_K: {
				bpf_log_op("A (0x%x) *= k (0x%x) = 0x%x", A, inst.k, A * inst.k);
				A *= inst.k;
				break;
			}
			case Op::JMP_JEQ_K: {
				bpf_log_op("PC += 0x%02x if A == K (0x%x == 0x%x) else 0x%02x (0x%02x)", inst.jt, A, inst.k, inst.jf, (A == inst.k) ? inst.jt : inst.jf);
				pc += (A == inst.k) ? inst.jt : inst.jf;
				break;
			}
			case Op::JMP_JSET_K: {
				bpf_log_op("PC += 0x%02x if A & k (0x%x & 0x%x) else 0x%02x (0x%02x)", inst.jt, A, inst.k, inst.jf, (A & inst.k) ? inst.jt : inst.jf);
				pc += (A & inst.k) ? inst.jt : inst.jf;
				break;
			}
			case Op::LDX_W_IMM: {
				bpf_log_op("X <- k (0x%02x)", inst.k);
				X = inst.k;
				break;
			}
			case Op::LD_B_IND: {
				auto val = load.template operator()<uint8_t>(X + inst.k);
				if(!val)
					return 0;
				bpf_log_op("A <- P[X+k:1 (0x%02x + 0x%02x)] (0x%hx)", X, inst.k, *val);
				A = *val;
				break;
			}
			case Op::LD_H_ABS: {
				auto val = load.template operator()<uint16_t>(inst.k);
				if(!val)
					return 0;
				bpf_log_op("A <- P[k:2 (0x%02x)] = 0x%hx", inst.k, *val);
				A = *val;
				break;
			}
			case Op::LD_H_IND: {
				auto val = load.template operator()<uint16_t>(X + inst.k);
				if(!val)
					return 0;
				bpf_log_op("A <- P[X+k:2 (0x%02x + 0x%02x)] (0x%hx)", X, inst.k, *val);
				A = *val;
				break;
			}
			case Op::LD_W_ABS: {
				auto val = load.template operator()<uint32_t>(inst.k);
				if(!val)
					return 0;
				bpf_log_op("A <- P[k:4 (0x%04x)] = 0x%x", inst.k, *val);
				A = *val;
				break;
			}
			case Op::LD_W_IND: {
				auto val = load.template operator()<uint32_t>(X + inst.k);
				if(!val)
					return 0;
				bpf_log_op("A <- P[X+k:4 (0x%02x + 0x%02x)] (0x%hx)", X, inst.k, *val);
				A = *val;
				break;
			}
			case Op::MISC_TAX: {
				bpf_log_op("X <- A (0x%02x)", A);
				X = A;
				break;
			}
			case Op::MISC_TXA: {
				bpf_log_op("A <- X (0x%02x)", X);
				A = X;
				break;
			}
			case Op::RET_K: {
				bpf_log_op("RET k (0x%02x)", inst.k);
				return inst.k;
			}
			case Op::RET_A: {
				bpf_log_op("RET A (0x%02x)", A);
				return A;
			}
			case Op::NEG: {
				bpf_log_op("NEG (0x%02x)", A);
				A = -A;
				break;
			}
		}

	}

	// prevented by validating that the last instruction is a return
	assert(!"invalid BPF filter with no return!");
}
