#include <string>
#include <vector>

#include "dream/translator/emit.h"

#include "doctest.h"

using dream::translator::emit_unit;
using dream::translator::EmitOptions;
using dream::translator::FunctionSpec;
using dream::translator::Image;

// The entry interrupt poll runs before the resume switch. On a resumed entry the guest is at
// resume_pc, so that is what SPC must record: with the function entry instead, a task switch taken
// at this poll came back to the entry and re-ran the prologue on the resumed frame's stack
// (Soulcalibur, docs/emitter-design.md "Non-local returns").
TEST_CASE("emit: the entry poll records resume_pc on a resumed entry") {
    Image image;
    image.base = 0x8C010000u;
    // mov #1,r0 ; rts ; nop
    image.bytes = {0x01, 0xE0, 0x0B, 0x00, 0x09, 0x00};
    FunctionSpec f;
    f.entry = 0x8C010000u;
    f.end = 0x8C010006u;
    const auto r = emit_unit(image, {f}, EmitOptions{});
    CHECK(r.source.find("c.pc = resume_pc ? resume_pc : 0x8c010000u; deliver_irq(c, m);") !=
          std::string::npos);
    CHECK(r.source.find("c.pc = 0x8c010000u; deliver_irq(c, m);") == std::string::npos);
}

// A branch that targets the delay slot of an unconditional branch: the landing pad emitted after
// the branch runs the slot instruction and continues at pc+4. Without that continuation the pad
// fell out of the function with its pushes still on the stack and the caller's epilogue popped a
// local as PR (Heavy Metal: Geomatrix 0x0C07F660; docs/engine-changes.md 2026-12-25).
TEST_CASE("emit: a landing pad for a branch into a delay slot falls through to pc+4") {
    Image image;
    image.base = 0x8C010000u;
    // tst r0,r0 ; bt.s +1 (to 0x08) ; nop ; jmp @r0 ; nop (slot, the bt.s target) ; nop ; rts ; nop
    image.bytes = {0x08, 0x20, 0x01, 0x8D, 0x09, 0x00, 0x2B, 0x40,
                   0x09, 0x00, 0x09, 0x00, 0x0B, 0x00, 0x09, 0x00};
    FunctionSpec fa;
    fa.entry = 0x8C010000u;
    fa.end = 0x8C01000Au;
    fa.name = "fa";
    FunctionSpec fb;
    fb.entry = 0x8C01000Au;
    fb.end = 0x8C010010u;
    fb.name = "fb";
    const auto r = emit_unit(image, {fa, fb}, EmitOptions{});
    CHECK(r.source.find("L_8c010006_skip:;\n    // falls through into the function at 0x8c01000a\n"
                        "    fb(c, m); return;") != std::string::npos);
}
