// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <mutex>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/program.h"

namespace Shader::Optimization {

// resogun: v_movrels/v_movreld address a VGPR relative to a base register with M0. Lowered as a
// compare and select over every register above the base, one program grew to 150,000 selects and
// NVIDIA took up to 20 s to compile its pipelines, stalling course loads. Here the registers from
// the lowest relative base up live in a private array; a relative access is one dynamic load or
// store, and plain accesses in that range use constant indices. The array has one spare slot at
// the end that takes out-of-range relative writes; out-of-range relative reads return V0, as the
// select chain did.
//
// Programs whose chains stay small keep them: private arrays usually live in local memory on the
// GPU, while short chains stay in registers. Only programs past VgprArraySelectBudget selects use
// the array. Programs with only relative reads (the common case) write through to it: the
// registers stay SSA values and only the relative reads load from the array. With every plain
// access an array load, the largest programs compiled 26% slower on NVIDIA.
// RESOGUN_VGPR_ARRAY=0 keeps the chains everywhere, =all uses the array everywhere and =loads
// uses array loads for plain reads too; each mode has its own shader cache version.
constexpr u32 VgprArraySelectBudget = 4096;

u32 VgprArrayMode() {
    static const u32 mode = [] {
        const char* const env = std::getenv("RESOGUN_VGPR_ARRAY");
        if (env && env[0] == '0') {
            return 1u;
        }
        if (env && env[0] == 'a') {
            return 2u;
        }
        if (env && env[0] == 'l') {
            return 0u;
        }
        return 3u;
    }();
    return mode;
}

// The translator's original lowering: one compare and select per register above the base.
static void LowerToSelectChain(IR::Block& block, IR::Inst& inst, u32 num_allocated_vgprs) {
    IR::IREmitter ir{block, IR::Block::InstructionList::s_iterator_to(inst)};
    const u32 reg = static_cast<u32>(inst.Arg(0).VectorReg());
    const IR::U32 index{inst.Arg(1)};
    if (inst.GetOpcode() == IR::Opcode::GetVectorRegisterIndexed) {
        IR::U32 value = ir.GetVectorReg<IR::U32>(IR::VectorReg::V0);
        for (u32 i = reg; i < num_allocated_vgprs; i++) {
            const IR::U1 cond = ir.IEqual(index, ir.Imm32(i - reg));
            value = IR::U32{
                ir.Select(cond, ir.GetVectorReg<IR::U32>(IR::VectorReg::V0 + i), value)};
        }
        inst.ReplaceUsesWithAndRemove(value);
        return;
    }
    const IR::U32 value{inst.Arg(2)};
    for (u32 i = reg; i < num_allocated_vgprs; i++) {
        const IR::U1 cond = ir.IEqual(index, ir.Imm32(i - reg));
        ir.SetVectorReg(IR::VectorReg::V0 + i,
                        IR::U32{ir.Select(cond, value,
                                          ir.GetVectorReg<IR::U32>(IR::VectorReg::V0 + i))});
    }
    inst.Invalidate();
}

void VgprArrayPass(IR::Program& program, u32 num_allocated_vgprs) {
    u32 base = std::numeric_limits<u32>::max();
    u64 selects = 0;
    bool indexed_writes = false;
    // Registers that hold SGPR spills (v_writelane/v_readlane) or feed v_readfirstlane stay out of
    // array reads: ReadLaneEliminationPass and sharp tracking follow them through SSA. Their writes
    // still store to the array, since a relative read can reach them.
    std::array<bool, IR::NumVectorRegs> lane_regs{};
    const auto mark_lane_source = [&](const IR::Value& value) {
        const IR::Inst* const source = value.TryInst();
        if (source && source->GetOpcode() == IR::Opcode::GetVectorRegister) {
            lane_regs[static_cast<u32>(source->Arg(0).VectorReg())] = true;
        }
    };
    for (IR::Block* const block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            switch (inst.GetOpcode()) {
            case IR::Opcode::GetVectorRegisterIndexed:
            case IR::Opcode::SetVectorRegisterIndexed: {
                const u32 reg = static_cast<u32>(inst.Arg(0).VectorReg());
                base = std::min(base, reg);
                selects += reg < num_allocated_vgprs ? num_allocated_vgprs - reg : 0;
                indexed_writes |= inst.GetOpcode() == IR::Opcode::SetVectorRegisterIndexed;
                break;
            }
            case IR::Opcode::ReadLane:
            case IR::Opcode::WriteLane:
            case IR::Opcode::ReadFirstLane:
                mark_lane_source(inst.Arg(0));
                break;
            case IR::Opcode::SetVectorRegister: {
                const IR::Inst* const value = inst.Arg(1).TryInst();
                if (value && value->GetOpcode() == IR::Opcode::WriteLane) {
                    lane_regs[static_cast<u32>(inst.Arg(0).VectorReg())] = true;
                }
                break;
            }
            default:
                break;
            }
        }
    }
    if (base == std::numeric_limits<u32>::max()) {
        return;
    }
    const u32 mode = VgprArrayMode();
    if (mode == 1 || (mode != 2 && selects <= VgprArraySelectBudget)) {
        for (IR::Block* const block : program.blocks) {
            for (IR::Inst& inst : block->Instructions()) {
                const IR::Opcode op = inst.GetOpcode();
                if (op == IR::Opcode::GetVectorRegisterIndexed ||
                    op == IR::Opcode::SetVectorRegisterIndexed) {
                    LowerToSelectChain(*block, inst, num_allocated_vgprs);
                }
            }
        }
        return;
    }
    const u32 length = num_allocated_vgprs - base;
    program.info.vgpr_array_size = length + 1;

    const auto in_range = [&](IR::VectorReg reg) {
        const u32 index = static_cast<u32>(reg);
        return index >= base && index < num_allocated_vgprs;
    };
    const auto in_array = [&](IR::VectorReg reg) {
        return in_range(reg) && !lane_regs[static_cast<u32>(reg)];
    };
    // A lane register inside the range keeps its SSA reads, but its writes still go to the array:
    // relative reads can reach it. Without the store they read a slot nothing wrote, which drew
    // the golfer's face grey (pixel shader e018fbaa, 12 decal layers).
    u32 lane_in_range = 0;
    for (u32 i = base; i < num_allocated_vgprs; i++) {
        lane_in_range += lane_regs[i] ? 1 : 0;
    }
    static std::mutex logged_mutex;
    static std::unordered_set<u64> logged;
    const bool first = lane_in_range != 0 && [&] {
        std::scoped_lock lock{logged_mutex};
        return logged.insert(program.info.pgm_hash).second;
    }();
    if (first) {
        std::printf("Shader VGPR array %#llx: %u lane registers in v%u..v%u write through\n",
                    static_cast<unsigned long long>(program.info.pgm_hash), lane_in_range, base,
                    num_allocated_vgprs - 1);
    }
    // Write-through: with only relative reads, the registers stay SSA values and every write in
    // the range also goes to the array, which only the relative reads load from. Most accesses
    // are plain ones, and as array loads they made the driver compile slowly.
    if (mode == 3 && !indexed_writes) {
        for (IR::Block* const block : program.blocks) {
            for (IR::Inst& inst : block->Instructions()) {
                switch (inst.GetOpcode()) {
                case IR::Opcode::SetVectorRegister: {
                    const IR::VectorReg reg = inst.Arg(0).VectorReg();
                    if (in_range(reg)) {
                        auto next = IR::Block::InstructionList::s_iterator_to(inst);
                        IR::IREmitter ir{*block, ++next};
                        ir.WriteVgprArray(ir.Imm32(static_cast<u32>(reg) - base),
                                          IR::U32{inst.Arg(1)});
                    }
                    break;
                }
                case IR::Opcode::GetVectorRegisterIndexed: {
                    IR::IREmitter ir{*block, IR::Block::InstructionList::s_iterator_to(inst)};
                    const u32 reg = static_cast<u32>(inst.Arg(0).VectorReg());
                    const IR::U32 index{inst.Arg(1)};
                    const IR::U1 in_range{
                        ir.ILessThan(index, ir.Imm32(num_allocated_vgprs - reg), false)};
                    const IR::U32 slot{ir.IAdd(index, ir.Imm32(reg - base))};
                    const IR::U32 value{
                        ir.ReadVgprArray(IR::U32{ir.Select(in_range, slot, ir.Imm32(0u))})};
                    const IR::U32 v0{ir.GetVectorReg<IR::U32>(IR::VectorReg::V0)};
                    inst.ReplaceUsesWithAndRemove(ir.Select(in_range, value, v0));
                    break;
                }
                default:
                    break;
                }
            }
        }
        return;
    }
    for (IR::Block* const block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            switch (inst.GetOpcode()) {
            case IR::Opcode::GetVectorRegister: {
                const IR::VectorReg reg = inst.Arg(0).VectorReg();
                if (in_array(reg)) {
                    inst.ReplaceOpcode(IR::Opcode::ReadVgprArray);
                    inst.SetArg(0, IR::Value{static_cast<u32>(reg) - base});
                }
                break;
            }
            case IR::Opcode::SetVectorRegister: {
                const IR::VectorReg reg = inst.Arg(0).VectorReg();
                if (in_array(reg)) {
                    inst.ReplaceOpcode(IR::Opcode::WriteVgprArray);
                    inst.SetArg(0, IR::Value{static_cast<u32>(reg) - base});
                } else if (in_range(reg)) {
                    auto next = IR::Block::InstructionList::s_iterator_to(inst);
                    IR::IREmitter ir{*block, ++next};
                    ir.WriteVgprArray(ir.Imm32(static_cast<u32>(reg) - base),
                                      IR::U32{inst.Arg(1)});
                }
                break;
            }
            case IR::Opcode::GetVectorRegisterIndexed: {
                IR::IREmitter ir{*block, IR::Block::InstructionList::s_iterator_to(inst)};
                const u32 reg = static_cast<u32>(inst.Arg(0).VectorReg());
                const IR::U32 index{inst.Arg(1)};
                const IR::U1 in_range{ir.ILessThan(index, ir.Imm32(num_allocated_vgprs - reg), false)};
                const IR::U32 slot{ir.IAdd(index, ir.Imm32(reg - base))};
                const IR::U32 value{ir.ReadVgprArray(IR::U32{ir.Select(in_range, slot, ir.Imm32(0u))})};
                const IR::U32 v0{in_array(IR::VectorReg::V0) ? ir.ReadVgprArray(ir.Imm32(0u))
                                           : ir.GetVectorReg<IR::U32>(IR::VectorReg::V0)};
                inst.ReplaceUsesWithAndRemove(ir.Select(in_range, value, v0));
                break;
            }
            case IR::Opcode::SetVectorRegisterIndexed: {
                IR::IREmitter ir{*block, IR::Block::InstructionList::s_iterator_to(inst)};
                const u32 reg = static_cast<u32>(inst.Arg(0).VectorReg());
                const IR::U32 index{inst.Arg(1)};
                const IR::U32 value{inst.Arg(2)};
                const IR::U1 in_range{ir.ILessThan(index, ir.Imm32(num_allocated_vgprs - reg), false)};
                const IR::U32 slot{ir.IAdd(index, ir.Imm32(reg - base))};
                ir.WriteVgprArray(IR::U32{ir.Select(in_range, slot, ir.Imm32(length))}, value);
                inst.Invalidate();
                break;
            }
            default:
                break;
            }
        }
    }
}

u32 VgprArrayReduction() {
    static const u32 reduction = [] {
        const char* const env = std::getenv("RESOGUN_VGPR_ARRAY_REDUCE");
        return env && env[0] >= '0' && env[0] <= '2' ? u32(env[0] - '0') : 2u;
    }();
    return reduction;
}

namespace {
using Slots = std::bitset<IR::NumVectorRegs + 1>;

// The number a value is known to be a multiple of, a power of two.
u32 KnownMultiple(const IR::Value& value) {
    const IR::Inst* const inst = value.TryInst();
    if (!inst) {
        return 1;
    }
    switch (inst->GetOpcode()) {
    case IR::Opcode::IMul32:
        for (size_t i = 0; i < 2; ++i) {
            // Only powers of two stay a factor when the product wraps.
            if (inst->Arg(i).IsImmediate() && std::has_single_bit(inst->Arg(i).U32())) {
                return inst->Arg(i).U32();
            }
        }
        return 1;
    case IR::Opcode::ShiftLeftLogical32:
        return inst->Arg(1).IsImmediate() ? 1u << (inst->Arg(1).U32() & 31) : 1u;
    default:
        return 1;
    }
}

// A relative access as VgprArrayPass makes it: `Select(value < limit, value + first, other)`.
struct Access {
    Slots slots;     ///< the ones it can reach
    IR::Value value; ///< slot - first of the slot it takes, for an index in range
    u32 first = 0;
};

Access FindAccess(const IR::Value& index, u32 size) {
    Access access{.value = index};
    if (index.IsImmediate()) {
        if (index.U32() < size) {
            access.slots.set(index.U32());
        }
        return access;
    }
    u32 first = 0, step = 1;
    const IR::Inst* const select = index.Inst();
    if (select->GetOpcode() == IR::Opcode::SelectU32 && select->Arg(2).IsImmediate() &&
        !select->Arg(1).IsImmediate()) {
        access.value = select->Arg(1);
        if (const IR::Inst* const add = access.value.Inst();
            add->GetOpcode() == IR::Opcode::IAdd32) {
            for (size_t i = 0; i < 2; ++i) {
                // Only with the range check on the value itself: otherwise the sum may have
                // wrapped, and the first slot is not known.
                const IR::Inst* const check = select->Arg(0).TryInst();
                if (add->Arg(i).IsImmediate() && check &&
                    check->GetOpcode() == IR::Opcode::ULessThan32 &&
                    check->Arg(0) == add->Arg(1 - i)) {
                    first = add->Arg(i).U32();
                    access.value = add->Arg(1 - i);
                    break;
                }
            }
        }
        step = KnownMultiple(access.value);
        // For an index out of range a read gives V0 and a write is dropped, whatever `other` is.
    }
    access.first = first;
    for (u64 i = first; i < size; i += step) {
        access.slots.set(i);
    }
    return access;
}
} // namespace

// resogun: a relative access usually steps by the four components of a vector, so it reaches a
// quarter of the registers. Where that leaves few enough choices, the array is replaced by the
// registers themselves: a read picks among them by the bits of its index, a write replaces the one
// its index names. The driver keeps an array in memory, and the two large ground shaders took five
// times the GPU time of ones without it.
bool VgprArrayToRegistersPass(IR::Program& program) {
    constexpr u32 Budget = 24576; ///< selects; NVIDIA took up to 20 s to compile 150,000
    const u32 size = program.info.vgpr_array_size;
    if (size == 0 || VgprArrayReduction() < 2) {
        return false;
    }
    Slots written;
    const auto for_accesses = [&](auto&& func) {
        for (IR::Block* const block : program.blocks) {
            for (IR::Inst& inst : block->Instructions()) {
                if (inst.GetOpcode() == IR::Opcode::ReadVgprArray ||
                    inst.GetOpcode() == IR::Opcode::WriteVgprArray) {
                    func(*block, inst, inst.GetOpcode() == IR::Opcode::WriteVgprArray);
                }
            }
        }
    };
    for_accesses([&](IR::Block&, IR::Inst& inst, bool write) {
        if (write) {
            written |= FindAccess(inst.Arg(0), size).slots;
        }
    });
    written.reset(size - 1); // the spare slot, only for writes out of range
    size_t selects = 0;
    for_accesses([&](IR::Block&, IR::Inst& inst, bool) {
        if (!inst.Arg(0).IsImmediate()) {
            selects += FindAccess(inst.Arg(0), size).slots.count();
        }
    });
    if (selects > Budget) {
        return false;
    }
    const u32 first_reg = program.next_reg_index;
    program.next_reg_index += size;
    const auto reg = [&](u32 slot) { return IR::VirtualReg{first_reg + slot, IR::Type::U32}; };
    {
        // A program can read a register it has not filled yet. The array held zeros there; left
        // undefined, the driver may use any value, and the ground around a golf hole turned black.
        IR::Block& entry = *program.blocks.front();
        IR::IREmitter ir{entry, entry.begin()};
        for (u32 slot = 0; slot < size; ++slot) {
            if (written.test(slot)) {
                ir.SetVirtualReg(reg(slot), ir.Imm32(0u));
            }
        }
    }
    const IR::Block* bits_block = nullptr;
    std::map<std::pair<const IR::Inst*, u32>, IR::U1> bits; ///< of the current block
    for_accesses([&](IR::Block& block, IR::Inst& inst, bool write) {
        const Access access = FindAccess(inst.Arg(0), size);
        IR::IREmitter ir{block, IR::Block::InstructionList::s_iterator_to(inst)};
        if (std::exchange(bits_block, &block) != &block) {
            bits.clear();
        }
        if (write) {
            const IR::Value value = inst.Arg(1);
            for (u32 slot = 0; slot < size; ++slot) {
                if (!access.slots.test(slot) || !written.test(slot)) {
                    continue;
                }
                ir.SetVirtualReg(
                    reg(slot),
                    inst.Arg(0).IsImmediate()
                        ? value
                        : IR::Value{ir.Select(ir.IEqual(IR::U32{inst.Arg(0)}, ir.Imm32(slot)),
                                              IR::U32{value},
                                              IR::U32{ir.GetVirtualReg(reg(slot))})});
            }
            inst.Invalidate();
            return;
        }
        // One that nothing writes reads as zero, not as one of the others.
        const auto read = [&](u32 slot) {
            return written.test(slot) ? IR::U32{ir.GetVirtualReg(reg(slot))} : ir.Imm32(0u);
        };
        // Halves by the highest bit in which the candidates differ, down to single registers.
        const auto pick = [&](auto&& self, std::span<const u32> among) -> IR::U32 {
            if (among.size() == 1) {
                return read(among[0] + access.first);
            }
            const u32 bit = std::bit_floor(among.front() ^ among.back());
            const auto middle = std::ranges::find_if(among, [&](u32 v) { return (v & bit) != 0; });
            const size_t below = size_t(middle - among.begin());
            const IR::U32 low = self(self, among.first(below));
            const IR::U32 high = self(self, among.subspan(below));
            if (low.IsImmediate() && high.IsImmediate()) {
                return low; // both zero
            }
            auto& cond = bits[{access.value.Inst(), bit}];
            if (cond.IsEmpty()) {
                cond = ir.INotEqual(ir.BitwiseAnd(IR::U32{access.value}, ir.Imm32(bit)),
                                    ir.Imm32(0u));
            }
            return IR::U32{ir.Select(cond, high, low)};
        };
        std::vector<u32> among;
        for (u32 slot = access.first; slot < size - 1; ++slot) { // the spare slot is never read
            if (access.slots.test(slot)) {
                among.push_back(slot - access.first);
            }
        }
        IR::U32 value = ir.Imm32(0u);
        if (inst.Arg(0).IsImmediate()) {
            value = read(inst.Arg(0).U32());
        } else if (!among.empty()) {
            value = pick(pick, among);
        }
        inst.ReplaceUsesWithAndRemove(value);
    });
    program.info.vgpr_array_size = 0;
    return true;
}

// resogun: with write-through (VgprArrayPass) every write to a register in the range also goes to
// the array, and most of those registers are reused before a relative read can see them. The driver
// keeps such writes: its array lives in memory, and the two large ground shaders took five times
// the GPU time of ones without it. This removes the writes no read can reach, by the usual
// backward liveness over the structured program, one bit per slot.
void VgprArrayDeadWritePass(IR::Program& program) {
    const u32 size = program.info.vgpr_array_size;
    if (size == 0 || VgprArrayReduction() < 1) {
        return;
    }
    const auto walk = [size](IR::Block& block, Slots live, bool remove) {
        auto& list = block.Instructions();
        for (auto it = list.rbegin(); it != list.rend(); ++it) {
            IR::Inst& inst = *it;
            if (inst.GetOpcode() == IR::Opcode::ReadVgprArray) {
                live |= FindAccess(inst.Arg(0), size).slots;
            } else if (inst.GetOpcode() == IR::Opcode::WriteVgprArray &&
                       inst.Arg(0).IsImmediate()) {
                const u32 slot = inst.Arg(0).U32();
                if (remove && !live.test(slot)) {
                    inst.Invalidate();
                }
                live.reset(slot);
            }
        }
        return live;
    };
    const auto live_out = [](const IR::Block& block, const auto& live_in) {
        Slots live;
        for (const IR::Block* const next : block.ImmSuccessors()) {
            if (const auto it = live_in.find(next); it != live_in.end()) {
                live |= it->second;
            }
        }
        return live;
    };
    std::unordered_map<const IR::Block*, Slots> live_in;
    for (bool changed = true; changed;) {
        changed = false;
        for (IR::Block* const block : program.post_order_blocks) {
            const Slots live = walk(*block, live_out(*block, live_in), false);
            Slots& known = live_in[block];
            changed |= live != known;
            known = live;
        }
    }
    for (IR::Block* const block : program.post_order_blocks) {
        walk(*block, live_out(*block, live_in), true);
    }
}

} // namespace Shader::Optimization
