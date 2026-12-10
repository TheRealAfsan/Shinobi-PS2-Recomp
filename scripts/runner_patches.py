"""Patches applied to the generated runner (devilkings-fork/ps2xRuntime/src/runner, not in the repository) after the
recompiler has written it. Safe to run more than once.

1. Resume points the recompiler left out (GitHub issue #6). A fragment (entry_XXXX) that the EE scheduler resumes in can
   run off its own end into code it does not contain: it sets ctx->pc to the next address P and returns, and the
   dispatcher has no function for P ("[guest-branch:missing-target]"), so the game stops dead. Options > Screen Position
   moved left or down did exactly that (SJIS_njVertex, 0x33f208). The code at P is in the parent function, so: a label at
   P there, a case for it in the parent's dispatch switch, and the parent registered for P in register_functions.cpp.

2. HUD mod: the game's HUD draw functions return straight away while ps2xHudHidden() (ps2_hud_mod.cpp) is true.

usage: python scripts/runner_patches.py [runner directory]
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
D = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'devilkings-fork', 'ps2xRuntime', 'src', 'runner')
REG = os.path.join(D, 'register_functions.cpp')


def read(path):
    with open(path, encoding='utf-8', errors='replace', newline='') as h:
        return h.read()


def write(path, text, nl):
    with open(path, 'w', encoding='utf-8', newline='') as h:
        h.write(text.replace('\n', nl))


# ---- 1. resume points --------------------------------------------------------------------------------------------
reg_raw = read(REG)
reg_nl = '\r\n' if '\r\n' in reg_raw else '\n'
reg = reg_raw.replace('\r\n', '\n')
base = int(re.search(r'g_ps2RecompiledFunctionTableBase = 0x([0-9a-f]+)u', reg).group(1), 16)
mapped = {int(m.group(2), 16) for m in re.finditer(r'= (\w+); // 0x([0-9a-f]+)', reg)}

funcs = []
dead = []
for f in os.listdir(D):
    if not f.endswith('.cpp') or f == 'register_functions.cpp':
        continue
    s = read(os.path.join(D, f)).replace('\r\n', '\n')
    r = re.search(r'// Address: 0x([0-9a-f]+) - 0x([0-9a-f]+)', s)
    if not r:
        continue
    start, end = int(r.group(1), 16), int(r.group(2), 16)
    funcs.append((start, end, f))
    t = re.search(r'\n    ctx->pc = 0x([0-9A-Fa-f]+)u;\n\}\s*$', s)
    if t:
        pc = int(t.group(1), 16)
        if pc > end and pc not in mapped:
            dead.append((f, pc))

added = []
for frag, P in dead:
    for start, end, f in sorted((x for x in funcs if x[0] < P <= x[1] and x[2] != frag), key=lambda x: x[0] - x[1]):
        path = os.path.join(D, f)
        raw = read(path)
        nl = '\r\n' if '\r\n' in raw else '\n'
        t = raw.replace('\r\n', '\n')
        i = t.find('\n    ctx->pc = 0x%Xu;\n    // 0x%x:' % (P, P))
        if i < 0:
            continue  # not at the top level of this function (a delay slot), or not here
        label = 'label_%x' % P
        if label + ':' not in t:
            t = t[:i + 1] + label + ':\n' + t[i + 1:]
        case = '        case 0x%xu: goto %s;\n' % (P, label)
        sw = re.search(r'\n    switch \(ctx->pc\) \{\n', t)
        if sw:
            if case not in t:
                t = t[:sw.end()] + case + t[sw.end():]
        else:
            k = t.find('#endif\n', t.find('void ' + f[:-4] + '('))
            if k < 0:
                continue
            k += len('#endif\n')
            t = t[:k] + '\n    switch (ctx->pc) {\n' + case + '        default: break;\n    }\n' + t[k:]
        write(path, t, nl)
        added.append((P, f[:-4]))
        break

if added:
    marker = '    }\n};\nstatic const GeneratedFunctionTableInitializer'
    assert reg.count(marker) == 1
    lines = ''.join('        g_ps2RecompiledFunctionTable[%du] = %s; // 0x%x LOCAL PATCH: resume point the recompiler left out\n'
                    % ((P - base) // 4, fn, P) for P, fn in added)
    write(REG, reg.replace(marker, lines + marker), reg_nl)
print('resume points added:', len(added), '(of', len(dead), 'fragments that end outside themselves)')

# ---- 2. HUD mod ----------------------------------------------------------------------------------------------------
HUD = [
    'Draw__14DrawPlayerInfoFv_0x3daac0', 'Draw__10DrawHPInfoFv_0x2f4fd0', 'Draw__12DrawTateInfoFv_0x2f3c80',
    'Draw__13DrawKunaiInfoFv_0x2f6de0', 'Draw__13DrawSLASHInfoFv_0x2f7930', 'Draw__12DrawMakimonoFv_0x3d90a0',
    'Draw__13DrawOboroCoinFv_0x3d6c80', 'Draw__9DrawGaugeFv_0x3d8310', 'Draw__13DrawBossGaugeFv_0x3d7b30',
    'Draw__12DrawDecGaugeFv_0x3d8820', 'DrawBossGauge02__FP6MlTaski_0x3d7cc0', 'Draw__7DrainHPFv_0x2f6600',
    'Draw__12VanishEffectFv_0x3db870', 'Draw__13VanishEffectsFv_0x3dba70',
]
# The scarf (Remove scarf mod): its own switch, ps2xScarfHidden().
SCARF = 'Draw__14CPlayerMufflerFv_0x2b8e60'
HOOK = ('    // LOCAL PATCH (HUD mod): with the HUD hidden (F5, [game] hide_hud) this HUD piece is not drawn.\n'
        '    {\n'
        '        extern bool ps2xHudHidden();\n'
        '        if (ps2xHudHidden())\n'
        '        {\n'
        '            ctx->pc = GPR_U32(ctx, 31);\n'
        '            return;\n'
        '        }\n'
        '    }\n')
hooked = 0
for name in HUD:
    path = os.path.join(D, name + '.cpp')
    raw = read(path)
    if 'ps2xHudHidden' in raw:
        continue
    nl = '\r\n' if '\r\n' in raw else '\n'
    t = raw.replace('\r\n', '\n')
    m = re.search(r'\n    ctx->pc = 0x0*%su;\n' % name.rsplit('_0x', 1)[1], t, re.I)
    if not m:
        print('HUD: no entry found in', name)
        continue
    write(path, t[:m.end()] + HOOK + t[m.end():], nl)
    hooked += 1
print('HUD draw functions hooked:', hooked, 'of', len(HUD))

path = os.path.join(D, SCARF + '.cpp')
raw = read(path)
if 'ps2xScarfHidden' not in raw:
    nl = '\r\n' if '\r\n' in raw else '\n'
    t = raw.replace('\r\n', '\n')
    m = re.search(r'\n    ctx->pc = 0x0*2b8e60u;\n', t, re.I)
    if m:
        t = t[:m.end()] + HOOK.replace('ps2xHudHidden', 'ps2xScarfHidden').replace(
            'with the HUD hidden (F5, [game] hide_hud) this HUD piece is not drawn', 'Remove scarf mod: the scarf is not drawn') + t[m.end():]
        write(path, t, nl)
        print('scarf draw hooked')

# ---- 3. Cinematic bars mod: EventAction::Draw's two band draws (EasyDrawPol2DZ at 0x307f58 and 0x307f9c) skipped while
# ps2xCinemaBarsHidden() (ps2_hud_mod.cpp). Skipping a call is the same as the call returning at once.
path = os.path.join(D, 'Draw__11EventActionFv_0x307ec0.cpp')
raw = read(path)
nl = '\r\n' if '\r\n' in raw else '\n'
t = raw.replace('\r\n', '\n')
bars = 0
if 'ps2xCinemaBarsHidden' not in t:
    for site, ret in (('0x307F58u', '0x307F60u'), ('0x307F9Cu', '0x307FA4u')):
        old = ('    if (!runtime->dispatchGuestBranch(rdram, ctx, 0x247740u, %s, %s, PS2Runtime::GuestBranchKind::DirectCall, "JAL")) {'
               % (site, ret))
        new = ('    if (!ps2xCinemaBarsHidden() && !runtime->dispatchGuestBranch(rdram, ctx, 0x247740u, %s, %s, '
               'PS2Runtime::GuestBranchKind::DirectCall, "JAL")) {' % (site, ret))
        if t.count(old) == 1:
            t = t.replace(old, new)
            bars += 1
    if bars:
        k = t.find('void Draw__11EventActionFv_0x307ec0(')
        t = t[:k] + 'bool ps2xCinemaBarsHidden(); // ps2_hud_mod.cpp (LOCAL PATCH: cinematic bars mod)\n' + t[k:]
        write(path, t, nl)
print('cinematic bar draws made optional:', bars, '(0 = already done)')

# ---- 4. Scarf body collision: after CPlayerMuffler::Main's own update (just before its call to ResetWind at 0x2b8df0),
# ps2xScarfCollide (ps2_scarf_collide.cpp) with the scarf object ($fp).
path = os.path.join(D, 'Main__14CPlayerMufflerFv_0x2b8a50.cpp')
raw = read(path)
nl = '\r\n' if '\r\n' in raw else '\n'
t = raw.replace('\r\n', '\n')
done = 0
if 'ps2xScarfCollide' not in t:
    old = 'label_2b8df0:\n'
    if t.count(old) == 1:
        t = t.replace(old, old + '''    // LOCAL PATCH (mod): the scarf slides around the body instead of through it (ps2_scarf_collide.cpp).
    {
        extern void ps2xScarfCollide(uint8_t *rdram, uint32_t muffler);
        ps2xScarfCollide(rdram, GPR_U32(ctx, 30));
    }
''')
        write(path, t, nl)
        done = 1
print('scarf collision hook added:', done, '(0 = already done)')

# ---- 5. Cinematic bars mod, second source: a scene can narrow HyScreen's clipping rectangle (+0x10..+0x1C, applied as
# the GS scissor by HyScreen::_settingToEnvironment, 0x3322c0) to a letterbox - the picture is then simply not drawn
# above and below. While ps2xCinemaBarsHidden() the per-frame copy of that rectangle is widened to the whole screen
# (HyScreen::_clippingRect then clamps it to the real size); the game's own value is left as it is.
path = os.path.join(D, '_settingToEnvironment__8HyScreenFv_0x3322c0.cpp')
raw = read(path)
done = 0
if 'ps2xCinemaBarsHidden' not in raw:
    nl = '\r\n' if '\r\n' in raw else '\n'
    t = raw.replace('\r\n', '\n')
    old = '    ctx->in_delay_slot = false;\n    ctx->pc = 0x332200u;\n'
    if t.count(old) == 1:
        t = t.replace(old, '''    ctx->in_delay_slot = false;
    // LOCAL PATCH (cinematic bars mod): the clipping rectangle's copy (sp+0x50..0x5C) to the whole screen.
    if (ps2xCinemaBarsHidden())
    {
        const uint32_t sp = GPR_U32(ctx, 29);
        float full[4] = {0.0f, 0.0f, 100000.0f, 100000.0f};
        { extern bool ps2xSplitClipX(float &, float &); ps2xSplitClipX(full[0], full[2]); } // LOCAL PATCH (split screen: this pass's half)
        for (uint32_t k = 0; k < 4u; ++k)
        {
            uint32_t bits;
            std::memcpy(&bits, &full[k], sizeof(bits));
            WRITE32(ADD32(sp, 0x50u + 4u * k), bits);
        }
    }
    ctx->pc = 0x332200u;
''')
        k = t.find('void _settingToEnvironment__8HyScreenFv_0x3322c0(')
        t = t[:k] + 'bool ps2xCinemaBarsHidden(); // ps2_hud_mod.cpp (LOCAL PATCH: cinematic bars mod)\n' + t[k:]
        write(path, t, nl)
        done = 1
print('cinematic bars (screen clipping) hook added:', done, '(0 = already done)')

# ---- 6. No sword hunger mod: CPlayer::MainControlMeters reads CheckSwordWake's answer at 0x24ad00 to decide whether the
# sword gauge, then the health, is drained; while ps2xSwordHungerOff() that answer is read as "asleep" there.
path = os.path.join(D, 'MainControlMeters__7CPlayerFv_0x24acc0.cpp')
raw = read(path)
done = 0
if 'ps2xSwordHungerOff' not in raw:
    nl = '\r\n' if '\r\n' in raw else '\n'
    t = raw.replace('\r\n', '\n')
    old = 'label_24ad00:\n'
    if t.count(old) == 1:
        t = t.replace(old, old + '    if (ps2xSwordHungerOff()) // LOCAL PATCH (mod): no sword hunger\n        SET_GPR_U64(ctx, 2, 0);\n')
        k = t.find('void MainControlMeters__7CPlayerFv_0x24acc0(')
        t = t[:k] + 'bool ps2xSwordHungerOff(); // ps2_hud_mod.cpp (LOCAL PATCH)\n' + t[k:]
        write(path, t, nl)
        done = 1
print('no sword hunger hook added:', done, '(0 = already done)')

# ---- 7. (research) HyScreen settings logged when they change (ps2xScreenTrace in ps2_hud_mod.cpp), at the start of
# HyScreen::_settingToEnvironment.
path = os.path.join(D, '_settingToEnvironment__8HyScreenFv_0x3322c0.cpp')
raw = read(path)
if 'ps2xScreenTrace' not in raw:
    nl = '\r\n' if '\r\n' in raw else '\n'
    t = raw.replace('\r\n', '\n')
    m = re.search(r'\n    ctx->pc = 0x3322C0u;\n', t)
    if m:
        t = t[:m.end()] + '    { extern void ps2xScreenTrace(const uint8_t *, uint32_t); ps2xScreenTrace(rdram, GPR_U32(ctx, 4)); }\n' + t[m.end():]
        write(path, t, nl)
        print('screen trace hook added')

# ---- 8. Cinematic bars mod: movies and story cutscenes keep their bars (the picture never covers them, so removing
# them shows leftover memory under the subtitles). Their Draw functions mark "keep bars" (ps2xKeepBarsMark in
# ps2_hud_mod.cpp); the GS-level filter (gs_bars.cpp) leaves bars alone while that mark is recent.
for name, pc in (('Draw__9movieTaskFv_0x242280.cpp', '0x242280u'), ('Draw__10TitleMovieFv_0x2416a0.cpp', '0x2416A0u'),
                 ('Draw__12cEventPlayerFv_0x2ffce0.cpp', '0x2FFCE0u')):
    path = os.path.join(D, name)
    raw = read(path)
    if 'ps2xKeepBarsMark' in raw:
        continue
    nl = '\r\n' if '\r\n' in raw else '\n'
    t = raw.replace('\r\n', '\n')
    m = re.search(r'\n    ctx->pc = ' + pc + r';\n', t, re.I)
    if m:
        t = t[:m.end()] + '    { extern void ps2xKeepBarsMark(); ps2xKeepBarsMark(); } // LOCAL PATCH (cinematic bars mod)\n' + t[m.end():]
        write(path, t, nl)
        print('keep-bars mark added:', name)
    else:
        print('keep-bars mark NOT added (pattern missing):', name)

# ---- 9. Cinematic bars mod: the TATE camera's bars are Ml_TexScreen / Ml_TexScreenPT effects; their Draw returns at
# once while ps2xTexScreenIsBar (ps2_hud_mod.cpp) says the effect is a full-width strip and the mod is on.
for name, pc in (('Draw__12Ml_TexScreenFv_0x3b1650.cpp', '3B1650'), ('Draw__14Ml_TexScreenPTFv_0x3b8d30.cpp', '3B8D30')):
    path = os.path.join(D, name)
    raw = read(path)
    if 'ps2xTexScreenIsBar' in raw:
        continue
    nl = '\r\n' if '\r\n' in raw else '\n'
    t = raw.replace('\r\n', '\n')
    m = re.search(r'\n    ctx->pc = 0x' + pc + r'u;\n', t, re.I)
    if not m:
        print('TexScreen hook NOT added (pattern missing):', name)
        continue
    hook = ('    // LOCAL PATCH (cinematic bars mod): a TATE bar is not drawn.\n'
            '    {\n'
            '        extern bool ps2xTexScreenIsBar(const uint8_t *, uint32_t);\n'
            '        if (ps2xTexScreenIsBar(rdram, GPR_U32(ctx, 4)))\n'
            '        {\n'
            '            ctx->pc = GPR_U32(ctx, 31);\n'
            '            return;\n'
            '        }\n'
            '    }\n')
    write(path, t[:m.end()] + hook + t[m.end():], nl)
    print('TexScreen hook added:', name)

# ---- 10. Fair final boss mod (ps2_fair_boss.cpp; how the fight works: reference/hiruko_boss.md). Each hook is a line of
# code put just before one instruction of Hiruko's (CEc380) or the talismans' (CEc225) code and does nothing while
# [game] fair_final_boss is off.
FAIR_DECL = 'bool ps2xFairBoss(); // ps2_fair_boss.cpp (LOCAL PATCH: fair final boss mod)\n'


def fair_hook(fname, before_pc, code, marker):
    """Put `code` just before the instruction at `before_pc` (after its label, so jumps to it run it too)."""
    path = os.path.join(D, fname)
    raw = read(path)
    if marker in raw:
        return 0
    nl = '\r\n' if '\r\n' in raw else '\n'
    t = raw.replace('\r\n', '\n')
    anchor = '\n    // 0x%x: ' % before_pc
    if t.count(anchor) != 1:
        print('fair boss: anchor 0x%x not found once in %s (%d)' % (before_pc, fname, t.count(anchor)))
        return 0
    k = t.index(anchor) + 1
    t = t[:k] + code + t[k:]
    if FAIR_DECL not in t:
        f = t.find('\nvoid ')
        t = t[:f + 1] + FAIR_DECL + t[f + 1:]
    write(path, t, nl)
    return 1


def fair_call_arg(fname, target, call_pc, code, marker):
    """Put `code` just before the call (jal) at `call_pc` to `target` is made (its delay slot has already run)."""
    path = os.path.join(D, fname)
    raw = read(path)
    if marker in raw:
        return 0
    nl = '\r\n' if '\r\n' in raw else '\n'
    t = raw.replace('\r\n', '\n')
    anchor = '    if (!runtime->dispatchGuestBranch(rdram, ctx, 0x%Xu, 0x%Xu, ' % (target, call_pc)
    if t.count(anchor) != 1:
        print('fair boss: call 0x%x at 0x%x not found once in %s (%d)' % (target, call_pc, fname, t.count(anchor)))
        return 0
    k = t.index(anchor)
    t = t[:k] + code + t[k:]
    if FAIR_DECL not in t:
        f = t.find('\nvoid ')
        t = t[:f + 1] + FAIR_DECL + t[f + 1:]
    write(path, t, nl)
    return 1


KB = 'KNOCK_BACK__15CEc380AnimationFii_0x319540.cpp'
DMG = 'Damage__6CEc380FP7IzPointP10SPowerData_0x317fc0.cpp'
MAIN = 'Main__6CEc380Fv_0x3178b0.cpp'
TP = 'Teleport__15CEc380AnimationFv_0x319c10.cpp'
TAUNT = 'TAUNT__15CEc380AnimationFii_0x318240.cpp'
IDLE2 = 'IDLE2__15CEc380AnimationFii_0x318570.cpp'
TALISMAN = 'ATTACK02__15CEc225AnimationFii_0x3ccc80.cpp'
SET_LOCK_OK, SET_DAMAGE_OK = 0x25B360, 0x252870
n = 0
# 1. Seals: the hit counter (+0xC6) jumps to the count that opens the seal (3, then 7) on the first counted hit.
n += fair_hook(KB, 0x319630,
               '    if (ps2xFairBoss()) { SET_GPR_U32(ctx, 2, 3u); WRITE16(ADD32(GPR_U32(ctx, 17), 198), 3u); } // LOCAL PATCH (fair boss 1a)\n',
               'fair boss 1a')
n += fair_hook(KB, 0x3197d0,
               '    if (ps2xFairBoss()) { SET_GPR_U32(ctx, 2, 7u); WRITE16(ADD32(GPR_U32(ctx, 17), 198), 7u); } // LOCAL PATCH (fair boss 1b)\n',
               'fair boss 1b')
# 2. No parry before the real fight: the hit's attack type (SPowerData+0xD) reads as a guard-breaking one.
n += fair_hook(DMG, 0x317fdc,
               '    if (ps2xFairBoss()) SET_GPR_U32(ctx, 2, 1u); // LOCAL PATCH (fair boss 2)\n',
               'fair boss 2')
# 3. No guard against slashes while idle in the real fight: his guard-break level (+0x515) reads as broken.
n += fair_hook(MAIN, 0x317e1c,
               '    if (ps2xFairBoss()) SET_GPR_U32(ctx, 3, 2u); // LOCAL PATCH (fair boss 3)\n',
               'fair boss 3')
# 8. Talismans come back twice as fast (the respawn timer's limit, performance +0xAC, halved).
n += fair_hook(MAIN, 0x317db4,
               '    if (ps2xFairBoss()) SET_GPR_U32(ctx, 3, GPR_U32(ctx, 3) / 2u); // LOCAL PATCH (fair boss 8)\n',
               'fair boss 8')
# Hiruko is on the stage (for 7): marked every frame from his Main.
n += fair_hook(MAIN, 0x3178b0,
               '    { extern void ps2xHirukoMark(); ps2xHirukoMark(); } // LOCAL PATCH (fair boss: Hiruko seen)\n',
               'fair boss: Hiruko seen')
# 4. Ground spots only in the real fight: the random pick's upper end (19) becomes 13 (spots 10-13 stand on the floor).
n += fair_hook(TP, 0x319c74,
               '    if (ps2xFairBoss() && GPR_U32(ctx, 5) == 19u) SET_GPR_U32(ctx, 5, 13u); // LOCAL PATCH (fair boss 4)\n',
               'fair boss 4')
# 5 + 6. While he laughs: hittable and lockable. While he fades out to teleport: still lockable (damage stays off).
for pc in (0x3182AC, 0x318378):
    n += fair_call_arg(TAUNT, SET_LOCK_OK, pc,
                       '    if (ps2xFairBoss()) SET_GPR_U32(ctx, 5, 1u); // LOCAL PATCH (fair boss 6 @%x)\n' % pc,
                       'fair boss 6 @%x' % pc)
for pc in (0x3182B8, 0x318384):
    n += fair_call_arg(TAUNT, SET_DAMAGE_OK, pc,
                       '    if (ps2xFairBoss()) SET_GPR_U32(ctx, 5, 1u); // LOCAL PATCH (fair boss 5 @%x)\n' % pc,
                       'fair boss 5 @%x' % pc)
n += fair_call_arg(IDLE2, SET_LOCK_OK, 0x3185D8,
                   '    if (ps2xFairBoss()) SET_GPR_U32(ctx, 5, 1u); // LOCAL PATCH (fair boss 6 @3185d8)\n',
                   'fair boss 6 @3185d8')
# 7. A talisman that blows itself up counts as killed: just after its blast is made (before action 0x25 is set).
n += fair_hook(TALISMAN, 0x3ccda4,
               '    { extern void ps2xFairBossTalismanBlast(uint8_t *, R5900Context *, PS2Runtime *, uint32_t);\n'
               '      ps2xFairBossTalismanBlast(rdram, ctx, runtime, READ32(ADD32(GPR_U32(ctx, 16), 168))); } // LOCAL PATCH (fair boss 7)\n',
               'fair boss 7')
# 9. Hittable while he fades out and back in to teleport (IDLE2's SetDamageOk(0) / SetHitOk(0) become 1).
for pc, target in ((0x3185E4, SET_DAMAGE_OK), (0x3185F0, 0x252880)):
    n += fair_call_arg(IDLE2, target, pc,
                       '    if (ps2xFairBoss()) SET_GPR_U32(ctx, 5, 1u); // LOCAL PATCH (fair boss 9 @%x)\n' % pc,
                       'fair boss 9 @%x' % pc)
# 9b. A hit during the fade ends IDLE2 early, so its own clean-up (constant material off, alpha 1) never runs: do it
# when the hit lands, or he stays see-through. CObjectBase +0x410 constant material, +0x414 its alpha flag, +0x420 alpha.
n += fair_hook(DMG, 0x317fc0,
               '    if (ps2xFairBoss() && READ32(ADD32(GPR_U32(ctx, 4), 0x410))) { WRITE32(ADD32(GPR_U32(ctx, 4), 0x410), 0u);'
               ' WRITE32(ADD32(GPR_U32(ctx, 4), 0x414), 0u); WRITE32(ADD32(GPR_U32(ctx, 4), 0x420), 0x3F800000u); }'
               ' // LOCAL PATCH (fair boss 9b)\n',
               'fair boss 9b')
print('fair final boss hooks added:', n, '(0 = already done; 16 on a fresh runner)')

# ---- 11. Infinite health mod (ps2_hud_mod.cpp ps2xInfiniteHealth, [game] infinite_health). CPlayer::Damage (0x24e010)
# subtracts the hit's damage from the health (+0x32C) from 0x24e1c8 on. Just before that, while the mod is on, it ends the
# way it does for a hit the game ignores (label 0x24e588: returns 3 = "no effect"), so no hit costs health. The floor
# damage and the other hit routes reach this same function through its virtual call. Hits of kind 7 / 8 (SPowerData +0xC:
# the game's instant kills - pits, death zones) still go through: the game lets them past invincibility too, and stopping
# them left Hotsuma stuck alive in the pit.
DMG_PLAYER = 'Damage__7CPlayerFP7IzPointP10SPowerData_0x24e010.cpp'
n = fair_hook(DMG_PLAYER, 0x24E1A4,
              '    { extern void ps2xPlayerHitTrace(uint8_t *, uint32_t, uint32_t); ps2xPlayerHitTrace(rdram, GPR_U32(ctx, 21), GPR_U32(ctx, 19)); } // LOCAL PATCH (player hit log)'+chr(10)+'    { extern bool ps2xInfiniteHealth(); const uint8_t kind = READ8(ADD32(GPR_U32(ctx, 19), 12)); if (ps2xInfiniteHealth() && kind != 7u && kind != 8u) goto label_24e588; } // LOCAL PATCH (infinite health; pits and death zones (kinds 7 / 8) still kill)'+chr(10),
              'LOCAL PATCH (infinite health)')
print('infinite health hook added:', n, '(0 = already done)')

# ---- 12. Jukebox (ps2_jukebox.cpp): which music track each ADX player starts. ADXT_StartFname(adxt, fname) starts a
# named file (the BGMxx_yy_zz?.ADX music); the other starts (AFS index, memory, stream joint) play something else on
# that player, so its replacement ends. The player's RNA output object (+0xC) is the stream ps2_cri_rna.cpp plays.
JUKE = 'extern void ps2xJukeboxStart(uint8_t *rdram, uint32_t adxt, uint32_t fname); // ps2_jukebox.cpp (LOCAL PATCH)'
n = 0
n += fair_hook('ADXT_StartFname_0x26fe48.cpp', 0x26FE48,
               '    { ' + JUKE + chr(10) + '      ps2xJukeboxStart(rdram, GPR_U32(ctx, 4), GPR_U32(ctx, 5)); } // LOCAL PATCH (jukebox fname)' + chr(10),
               'LOCAL PATCH (jukebox fname)')
for fname, pc in (('ADXT_StartAfs_0x26fd70.cpp', 0x26FD70), ('ADXT_StartSj_0x26ec88.cpp', 0x26EC88)):
    n += fair_hook(fname, pc,
                   '    { ' + JUKE + chr(10) + '      ps2xJukeboxStart(rdram, GPR_U32(ctx, 4), 0u); } // LOCAL PATCH (jukebox other)' + chr(10),
                   'LOCAL PATCH (jukebox other)')
print('jukebox hooks added:', n, '(0 = already done; 3 on a fresh runner)')

# ---- 13. Languages (ps2_lang_overlay.cpp): a story movie's audio track. HySfdPlayer::setSoundChannel(this, ch) passes
# ch (0 Japanese / 1 English on the US movies) to mwPlySetAudioCh; with another language chosen, the European movies
# are played and their track for that language is asked for instead (0 English, 1 French, 2 Italian, 3 German, 4 Spanish).
n = fair_hook('setSoundChannel__11HySfdPlayerFUc_0x243190.cpp', 0x243190,
              '    { extern int ps2xLangMovieChannel(int requested); // ps2_lang_overlay.cpp (LOCAL PATCH)' + chr(10) +
              '      SET_GPR_U32(ctx, 5, (uint32_t)ps2xLangMovieChannel((int)(GPR_U32(ctx, 5) & 0xFFu))); } // LOCAL PATCH (languages movie audio)' + chr(10),
              'LOCAL PATCH (languages movie audio)')
print('languages movie audio hook added:', n, '(0 = already done)')
# ---- 13b. (v0.7.2, player report "Italian: the movies still play in English") The European movies' tracks are in the
# European game's own order, 0 English, 1 French, 2 Italian, 3 German, 4 Spanish (its language table reads ENG, FRN, ITL,
# GER, SPA; track = language - 1): Italian had played the German track. Also, movieTask::actSetup calls setSoundChannel only
# when the movie's track byte (+0xC4) is not 0, and some scenes pass 0 (the movie then played track 0, English). Just
# before that test, ps2xLangMovieTrack picks the track from the movie's name (+0x74). 0x2420a8 is also an entry of its own
# (entry_002420a8), so both copies get it. Checked against a recording of the game's audio: it matches the Italian track exactly.
MOVIE_TRACK = ('    { extern int ps2xLangMovieTrack(const char *path, int requested); // ps2_lang_overlay.cpp (LOCAL PATCH)' + chr(10) +
               '      const uint32_t movieName = READ32(ADD32(GPR_U32(ctx, 16), 0x74));' + chr(10) +
               '      SET_GPR_U32(ctx, 5, (uint32_t)ps2xLangMovieTrack(movieName ? reinterpret_cast<const char *>(rdram + (movieName & PS2_RAM_MASK)) : nullptr,' + chr(10) +
               '                                                         (int)(GPR_U32(ctx, 5) & 0xFFu))); } // LOCAL PATCH (languages movie track)' + chr(10))
n = 0
for fname in ('actSetup__9movieTaskFv_0x242070.cpp', 'entry_002420a8_0x2420a8.cpp'):
    n += fair_hook(fname, 0x2420AC, MOVIE_TRACK, 'LOCAL PATCH (languages movie track)')
print('languages movie track hooks added:', n, '(0 = already done; 2 on a fresh runner)')
# ---- 13c. (v0.7.3) Subtitles on by default ([language] subtitles, ps2_lang_overlay.cpp ps2xSubtitlesForced).
# GameSystem::IsSubtitle: lw v1, 0x270(a0); lui v0, 0x8000; jr ra; and v0, v1, v0. Just before the jr, bit 31 of v1 is set
# when the setting is on, so the answer is yes.
n = fair_hook('IsSubtitle__10GameSystemFv_0x238030.cpp', 0x238038,
              '    { extern bool ps2xSubtitlesForced(); if (ps2xSubtitlesForced()) SET_GPR_U32(ctx, 3, GPR_U32(ctx, 3) | 0x80000000u); } // LOCAL PATCH (subtitles on)' + chr(10),
              'LOCAL PATCH (subtitles on)')
print('subtitles-on hook added:', n, '(0 = already done; 1 on a fresh runner)')
# ---- 13d. (v0.7.3) Subtitles in the chosen European language: StringsDat::GetString(this, letter, id) only returns a
# line tagged with the letter asked for; the US game asks for E / J, the European files are tagged F / G / I / S.
# ps2xLangSotLetter answers for the chosen text language (ps2_lang_overlay.cpp).
n = fair_hook('GetString__10StringsDatFUcUi_0x261a10.cpp', 0x261a10,
              '    { extern int ps2xLangSotLetter(int letter); SET_GPR_U32(ctx, 5, (uint32_t)ps2xLangSotLetter((int)(GPR_U32(ctx, 5) & 0xFFu))); } // LOCAL PATCH (text letter)' + chr(10),
              'LOCAL PATCH (text letter)')
print('text letter hook added:', n, '(0 = already done; 1 on a fresh runner)')

# ---- 14. 1:1 mouse aiming (ps2_runtime.cpp ps2xMouseAimX / Y). The camera reads the right stick with PadGetAnalogX2 /
# PadGetAnalogY2 and turns value / 128 x 768 angle units a frame; just after each read, the mouse movement since the last
# frame is added to the value (no smoothing, no top speed). _MovePad reads both; _MovePadOtherFollow (the lock-on camera)
# reads the vertical one only.
MOVEPAD = 'ps2__MovePad__13CCameraManageFP10CameraBasei_0x2e6640.cpp'
OTHERFOLLOW = 'ps2__MovePadOtherFollow__13CCameraManageFP10CameraBasei_0x2e6910.cpp'
AIMX = '    { extern int ps2xMouseAimX(int stick); SET_GPR_S32(ctx, 2, ps2xMouseAimX((int32_t)GPR_U32(ctx, 2))); } // LOCAL PATCH (mouse aim x)' + chr(10)
AIMY = '    { extern int ps2xMouseAimY(int stick); SET_GPR_S32(ctx, 2, ps2xMouseAimY((int32_t)GPR_U32(ctx, 2))); } // LOCAL PATCH (mouse aim y)' + chr(10)
n = 0
n += fair_hook(MOVEPAD, 0x2E66D8, AIMX, 'LOCAL PATCH (mouse aim x)')
n += fair_hook(MOVEPAD, 0x2E670C, AIMY, 'LOCAL PATCH (mouse aim y)')
n += fair_hook(OTHERFOLLOW, 0x2E69A0, AIMY, 'LOCAL PATCH (mouse aim y)')
print('mouse aim hooks added:', n, '(0 = already done; 3 on a fresh runner)')
# LOCAL PATCH (mouse camera did not turn): _MovePad reads the camera stick only when PadGetPush says a right-stick direction is
# pushed (0x2e66b8); a mouse alone never pushed it. After that call, while mouse movement waits, the answer is yes.
n = fair_hook(MOVEPAD, 0x2E66C0, '    { extern bool ps2xMouseAimWants(); if (GPR_U32(ctx, 2) == 0u && ps2xMouseAimWants()) SET_GPR_U32(ctx, 2, 1u); } // LOCAL PATCH (mouse wants the camera)' + chr(10), 'LOCAL PATCH (mouse wants the camera)')
print('mouse camera push hook added:', n)

# ---- 15. Field of view (GitHub issue #23; ps2_hud_mod.cpp ps2xFovApply / ps2xFovRestore). HyScreen::_settingToEnvironment
# reads the screen's projection distance (HyScreen +0x30, 554.3 in a stage) for the two calls that build the 3D view
# (func_1A49B0 at 0x332310, func_351950 at 0x33235c). Just before the first, the distance is scaled by the [video] fov
# setting (a shorter distance = a wider view); just after the second it is put back, so the game's own value never
# changes.
SETENV = '_settingToEnvironment__8HyScreenFv_0x3322c0.cpp'
n = 0
n += fair_hook(SETENV, 0x332310, '    { extern void ps2xFovApply(uint8_t *, uint32_t); ps2xFovApply(rdram, GPR_U32(ctx, 19)); } // LOCAL PATCH (fov apply)' + chr(10), 'LOCAL PATCH (fov apply)')
n += fair_hook(SETENV, 0x332364, '    { extern void ps2xFovRestore(uint8_t *, uint32_t); ps2xFovRestore(rdram, GPR_U32(ctx, 19)); } // LOCAL PATCH (fov restore)' + chr(10), 'LOCAL PATCH (fov restore)')
print('field of view hooks added:', n, '(0 = already done; 2 on a fresh runner)')

# ---- 16. No camera recentering (GitHub issue #22; ps2_hud_mod.cpp ps2xCameraKeepYaw). In CCameraManage::_FollowTarget,
# just after VectorToRotation (0x2e5c14) has put the yaw from the camera's trailing position into sp+0x124, that yaw is
# replaced by the camera's own when the mod is on.
n = fair_hook('ps2__FollowTarget__13CCameraManageFP10CameraBase_0x2e59c0.cpp', 0x2E5C1C,
              '    { extern void ps2xCameraKeepYaw(uint8_t *, uint32_t, uint32_t, uint32_t); ps2xCameraKeepYaw(rdram, GPR_U32(ctx, 18), GPR_U32(ctx, 17), GPR_U32(ctx, 29)); } // LOCAL PATCH (no camera recentering)' + chr(10),
              'LOCAL PATCH (no camera recentering)')
print('no camera recentering hook added:', n, '(0 = already done; 1 on a fresh runner)')

# ---- 17. Final boss health (ps2_fair_boss.cpp ps2xFinalBossHealth): in CEc380 KNOCK_BACK, just before the boss gauge is
# created from Hiruko's health (lw a1, 0x32C(a0) at 0x319888), the health is reduced to the chosen share.
n = fair_hook('KNOCK_BACK__15CEc380AnimationFii_0x319540.cpp', 0x319888,
              '    { extern void ps2xFinalBossHealth(uint8_t *, uint32_t); ps2xFinalBossHealth(rdram, GPR_U32(ctx, 4)); } // LOCAL PATCH (final boss health)' + chr(10),
              'LOCAL PATCH (final boss health)')
print('final boss health hook added:', n, '(0 = already done; 1 on a fresh runner)')

# ---- 18. Round HUD in widescreen (ps2_hud_mod.cpp ps2xHud2D*; Reddit request). At 16:9 the 2D layer is drawn for 4:3 and
# stretched with the picture, so the health ring and the rest of the HUD come out 33% wide. Each HUD Draw function (the
# HUD list above) says it is drawing on entry and stops saying so at every return (jr $ra); while it draws, the three 2D
# draw functions narrow the X of the vertices they are given just before copying them into the drawing packet
# (KfpSetHyTextureVertex / KfpSetHyPolygonVertex) and put the game's own values back straight after the copy.
n = 0
for idx, name in enumerate(HUD):
    path = os.path.join(D, name + '.cpp')
    raw = read(path)
    if 'LOCAL PATCH (round HUD enter)' in raw:
        continue
    nl = '\r\n' if '\r\n' in raw else '\n'
    t = raw.replace('\r\n', '\n')
    hide_end = ('        if (ps2xHudHidden())\n        {\n            ctx->pc = GPR_U32(ctx, 31);\n            return;\n'
                '        }\n    }\n')
    if hide_end not in t:
        print('round HUD: hide-HUD hook missing in', name)
        continue
    t = t.replace(hide_end, hide_end + '    { extern void ps2xHud2DEnter(int); ps2xHud2DEnter(%d); } // LOCAL PATCH (round HUD enter)\n' % idx, 1)
    t, k = re.subn(r'(\n)(    // 0x[0-9a-f]+: 0x3e00008  jr          \$ra\n)',
                   r'\1    { extern void ps2xHud2DLeave(); ps2xHud2DLeave(); } // LOCAL PATCH (round HUD leave)\n\2', t)
    write(path, t, nl)
    n += 1
print('round HUD: HUD draw functions marked:', n, '(0 = already done)')
# A HUD Draw that ends with a tail jump (j func_..., e.g. DrawKunaiInfo into Draw2DPoly) never reaches its jr $ra: it
# stops saying it draws after the 2D draw it jumped into has copied its vertices (ps2xHud2DTailLeave / Restore).
n = 0
for name in HUD:
    path = os.path.join(D, name + '.cpp')
    raw = read(path)
    if 'LOCAL PATCH (round HUD tail)' in raw:
        continue
    nl = '\r\n' if '\r\n' in raw else '\n'
    t = raw.replace('\r\n', '\n')
    t, k = re.subn(r'(\n)(    // 0x[0-9a-f]+: 0x[0-9a-f]+  j           func_[0-9A-F]+\n)',
                   r'\1    { extern void ps2xHud2DTailLeave(); ps2xHud2DTailLeave(); } // LOCAL PATCH (round HUD tail)\n\2', t)
    if k:
        write(path, t, nl)
        n += k
print('round HUD: tail jumps marked:', n, '(0 = already done)')
n = 0
for fname, call, target, back, count, stride, raoff in [
        ('HyPolygon2DDrawList__FPC15HyTextureVertexiii_0x3373b0.cpp', 0x33745C, 0x355A40, 0x337464, 'GPR_U32(ctx, 6)', 0x18, 0x50),
        ('HyPolygon2DDrawStrip__FPC15HyTextureVertexii_0x337270.cpp', 0x337314, 0x355A40, 0x33731C, 'GPR_U32(ctx, 6)', 0x18, 0x40),
        ('HyPolygon2DDrawStrip__FPC15HyPolygonVertexii_0x336f80.cpp', 0x337004, 0x355C20, 0x33700C, 'GPR_U32(ctx, 6)', 0x10, 0x40)]:
    n += fair_call_arg(fname, target, call,
                       '    { extern void ps2xHud2DSqueeze(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t); ps2xHud2DSqueeze(rdram, GPR_U32(ctx, 5), %s, GPR_U32(ctx, 7), 0x%x, ADD32(GPR_U32(ctx, 29), 0x%x)); } // LOCAL PATCH (round HUD squeeze)\n' % (count, stride, raoff),
                       'LOCAL PATCH (round HUD squeeze)')
    n += fair_hook(fname, back, '    { extern void ps2xHud2DRestore(uint8_t *); ps2xHud2DRestore(rdram); } // LOCAL PATCH (round HUD restore)\n',
                   'LOCAL PATCH (round HUD restore)')
print('round HUD: 2D draw hooks added:', n, '(0 = already done; 6 on a fresh runner)')

# ---- 19. (co-op research) Split screen test: PS2X_SPLIT_TEST=1 renders the frame twice (ps2_coop.cpp): RootMain's
# GetGameScreen -> SetScreen -> GetGameCamera -> SetCamera -> HyEnv::Render (0x233cc8..0x233cf4) runs once with the
# left half of the screen and again with the right half. Game logic runs once (ExecMain before it).
# (the recompiler also split the code from 0x233cac on into its own fragment, which is what runs after ExecCleanUp:
# both copies get the hooks)
n = 0
for ROOT in ('RootMain_0x233c30.cpp', 'entry_00233cac_0x233cac.cpp'):
    n += fair_hook(ROOT, 0x233CC8, 'label_split_233cc8: // LOCAL PATCH (split screen again)' + chr(10), 'LOCAL PATCH (split screen again)')
    n += fair_hook(ROOT, 0x233CD0, '    { extern void ps2xSplitScreenSet(uint8_t *, uint32_t, uint32_t, uint32_t); ps2xSplitScreenSet(rdram, GPR_U32(ctx, 2), GPR_U32(ctx, 16), GPR_U32(ctx, 28)); } // LOCAL PATCH (split screen set)' + chr(10), 'LOCAL PATCH (split screen set)')
    n += fair_hook(ROOT, 0x233CFC, '    { extern bool ps2xSplitScreenAgain(uint8_t *); if (ps2xSplitScreenAgain(rdram)) goto label_split_233cc8; } // LOCAL PATCH (split screen render twice)' + chr(10), 'LOCAL PATCH (split screen render twice)')
# The code after HyEnv::Render is its own fragment too (entry_00233cfc): the second pass starts there by handing
# the frame back to 0x233cac (HyEnvGet, then the screen / camera / render calls again).
n += fair_hook('entry_00233cfc_0x233cfc.cpp', 0x233CFC, '    { extern bool ps2xSplitScreenAgain(uint8_t *); if (ps2xSplitScreenAgain(rdram)) { ctx->pc = 0x233CACu; return; } } // LOCAL PATCH (split screen render twice, fragment)' + chr(10), 'LOCAL PATCH (split screen render twice, fragment)')
print('split screen test hooks added:', n, '(0 = already done; 7 on a fresh runner)')

# ---- 20. (co-op research) Split screen: MlTaskSystem::ExecDraw runs twice a frame (PS2X_SPLIT_TEST=1); before each pass
# the game's own KfSetGsRegister (0x357e00) puts a LABEL marker in the GS stream, and one more after the second pass;
# gs_frontend.cpp turns them into shifted XYOFFSETs and clamps SCISSOR to each pass's half (ps2_coop.cpp).
PASS = '    { extern uint64_t ps2xSplitDrawMarker(uint8_t *); const uint64_t splitMark = ps2xSplitDrawMarker(rdram);\n      if (splitMark) { SET_GPR_U32(ctx, 4, 0x62u); SET_GPR_U64(ctx, 5, splitMark); SET_GPR_U32(ctx, 6, 3u); SET_GPR_U32(ctx, 31, 0x233C88u); ctx->pc = 0x357E00u;\n        if (!runtime->dispatchGuestBranch(rdram, ctx, 0x357E00u, 0x233C84u, 0x233C88u, PS2Runtime::GuestBranchKind::DirectCall, "JAL")) return;\n        ctx->pc = 0x233C88u; goto label_233c88; } } // LOCAL PATCH (split screen draw pass)\n'
AFTER = '    { extern int ps2xSplitDrawAfter(uint8_t *); const int splitNext = ps2xSplitDrawAfter(rdram);\n      if (splitNext == 1) { ctx->pc = 0x233C88u; goto label_233c88; }\n      if (splitNext == 2) { SET_GPR_U32(ctx, 4, 0x62u); SET_GPR_U64(ctx, 5, 0x53504C5400000002ull); SET_GPR_U32(ctx, 6, 3u); SET_GPR_U32(ctx, 31, 0x233C90u); ctx->pc = 0x357E00u;\n        if (!runtime->dispatchGuestBranch(rdram, ctx, 0x357E00u, 0x233C8Cu, 0x233C90u, PS2Runtime::GuestBranchKind::DirectCall, "JAL")) return;\n        ctx->pc = 0x233C90u; goto label_233c90; } } // LOCAL PATCH (split screen draw again)\n'
n = 0
for ROOT in ('RootMain_0x233c30.cpp', 'entry_00233c7c_0x233c7c.cpp'):
    n += fair_hook(ROOT, 0x233C88, PASS, 'LOCAL PATCH (split screen draw pass)')
    n += fair_hook(ROOT, 0x233C90, AFTER, 'LOCAL PATCH (split screen draw again)')
print('split screen draw-pass hooks added:', n, '(0 = already done; 4 on a fresh runner)')

# ---- 21. (co-op) Split screen, two-frame version (PS2X_SPLIT_TEST=1, ps2_coop.cpp + gs_pcsx2.cpp splitCapture): each
# shown frame is two game frames. Pass A = the normal frame (logic + draw) without the vsync wait; pass B = draw only
# (RootMain skips ExecPre/ExecMain and ExecPost/CleanUp, ps2_main skips the pad / sound services, GameSystem::Render
# skips the time counters) and waits for the vsync. After each GameSystem::StartDraw (its HySystemBeginFrame sends the
# previous pass to the GS) a VIF1 marker takes the PCSX2 picture of that pass; the two pictures are joined side by side.
# Every fragment copy of an instruction gets the hook: a goto where the target label is in the file, else a hand-over.
def split_hook(files, pc, cond, target, marker, pre=''):
    k = 0
    for fname in files:
        raw = read(os.path.join(D, fname))
        if ('// 0x%x: ' % pc) not in raw:
            continue
        jump = ('ctx->pc = 0x%Xu; goto label_%x;' % (target, target)) if ('label_%x:' % target) in raw else ('ctx->pc = 0x%Xu; return;' % target)
        k += fair_hook(fname, pc, ('    { %s if (%s) { %s%s } } // %s' % (cond[0], cond[1], pre, jump, marker)) + chr(10), marker)
    return k
MAIN = ['ps2_main_0x234240.cpp', 'entry_00234298_0x234298.cpp', 'entry_002342bc_0x2342bc.cpp', 'entry_00234310_0x234310.cpp']
ROOTS = ['RootMain_0x233c30.cpp', 'entry_00233c7c_0x233c7c.cpp']
RENDER = ['Render__10GameSystemFv_0x23a240.cpp', 'entry_0023a290_0x23a290.cpp']
PB = ('extern bool ps2xSplitPassB();', 'ps2xSplitPassB()')
PA = ('extern bool ps2xSplitPassA();', 'ps2xSplitPassA()')
n = 0
for fname in MAIN:
    if '// 0x2342a0: ' in read(os.path.join(D, fname)):
        n += fair_hook(fname, 0x2342A0, '    { extern std::function<void()> ps2xSplitAfterKick(); runtime->memory().queueVif1Marker(ps2xSplitAfterKick()); } // LOCAL PATCH (split frame picture)\n', 'LOCAL PATCH (split frame picture)')
n += split_hook(MAIN, 0x2342C0, PB, 0x2342E8, 'LOCAL PATCH (split frame B: no pad / sound services)')
n += split_hook(MAIN, 0x234310, ('extern bool ps2xSplitLoopAgain();', 'ps2xSplitLoopAgain()'), 0x234298, 'LOCAL PATCH (split frame B next)')
n += split_hook(ROOTS, 0x233C4C, ('extern bool ps2xSplitSkipPreB();', 'ps2xSplitSkipPreB()'), 0x233C7C, 'LOCAL PATCH (split frame B: no game logic)')
n += split_hook(ROOTS, 0x233C54, PB, 0x233C7C, 'LOCAL PATCH (split frame B: no ExecMain)')
n += split_hook(ROOTS, 0x233C9C, ('extern bool ps2xSplitSkipPostB();', 'ps2xSplitSkipPostB()'), 0x233CA4, 'LOCAL PATCH (split frame B: no post)')
n += split_hook(ROOTS, 0x233CA4, ('extern bool ps2xSplitSkipCleanB();', 'ps2xSplitSkipCleanB()'), 0x233CAC, 'LOCAL PATCH (split frame B: no clean up)')
n += split_hook(ROOTS, 0x233C7C, ('extern bool ps2xSplitSkipDrawB();', 'ps2xSplitSkipDrawB()'), 0x233CAC, 'LOCAL PATCH (split B no draw)')
# HySystemBeginFrame: in split mode the kick is made even while the other pass's transfer has not signalled FINISH.
for fname in ('HySystemBeginFrame_0x332a00.cpp', 'entry_00332aa0_0x332aa0.cpp'):
    n += fair_hook(fname, 0x332AA8, '    { extern bool ps2xSplitKickAlways(); if (ps2xSplitKickAlways()) SET_GPR_U32(ctx, 3, 1u); } // LOCAL PATCH (split kick always)' + chr(10), 'LOCAL PATCH (split kick always)')
n += split_hook(RENDER, 0x23A290, PA, 0x23A298, 'LOCAL PATCH (split frame A: no vsync wait)')
n += split_hook(RENDER, 0x23A24C, ('extern bool ps2xSplitSkipCountersB();', 'ps2xSplitSkipCountersB()'), 0x23A270, 'LOCAL PATCH (split frame B: no time counters)', 'SET_GPR_U64(ctx, 16, GPR_U64(ctx, 4)); ')
print('split screen two-frame hooks added:', n, '(0 = already done; 18 on a fresh runner)')
# Pass B's camera (ps2_coop.cpp ps2xSplitCamera): set for pass A's HyEnv::Render, put back right after it.
for fname in ROOTS + ['entry_00233cac_0x233cac.cpp', 'entry_00233cfc_0x233cfc.cpp']:
    raw = read(os.path.join(D, fname))
    if '// 0x233ce4: ' in raw:
        n += fair_hook(fname, 0x233CE4, '    { extern void ps2xSplitCamera(uint8_t *, uint32_t); ps2xSplitCamera(rdram, GPR_U32(ctx, 2)); } // LOCAL PATCH (split camera)\n', 'LOCAL PATCH (split camera)')
    if '// 0x233cfc: ' in raw:
        n += fair_hook(fname, 0x233CFC, '    { extern void ps2xSplitCameraRestore(uint8_t *); ps2xSplitCameraRestore(rdram); } // LOCAL PATCH (split camera restore)\n', 'LOCAL PATCH (split camera restore)')
print('split camera hooks added (total):', n)

# ---- 21b. Pass B's camera and stage render (the stage's models are drawn by StageCntl::Post = HyEnv::Render(StageCntl +0xDC);
# pass B skips ExecPost, so the after-draw hook renders the stage env itself, with player 2's camera still in).
# Pass B's camera (ps2_coop.cpp ps2xSplitCameraBefore / After): StageCntl's HyCamera gets player 2's eye for
# pass B's ExecDraw and its matrix and StageCntl's cached camera info are rebuilt at once (HyCamera::_updateMatrix 0x32cf10, StageCntl::CameraInfoUpdate 0x2d26e0, called from the hook); after the
# draw it is put back and rebuilt again.
CAM_BEFORE = '    { extern uint32_t ps2xSplitCamStep(uint8_t *, int, uint32_t *); uint32_t splitFn = 0; const uint32_t splitArg = ps2xSplitCamStep(rdram, 0, &splitFn);\n      if (splitFn) { SET_GPR_U32(ctx, 4, splitArg); SET_GPR_U32(ctx, 5, 1u); SET_GPR_U32(ctx, 31, 0x233C88u); ctx->pc = splitFn;\n        if (!runtime->dispatchGuestBranch(rdram, ctx, splitFn, 0x233C84u, 0x233C88u, PS2Runtime::GuestBranchKind::DirectCall, "JAL")) return;\n        ctx->pc = 0x233C88u; goto label_233c88; } } // LOCAL PATCH (split camera before draw)\n'
CAM_AFTER = '    { extern uint32_t ps2xSplitCamStep(uint8_t *, int, uint32_t *); uint32_t splitFn = 0; const uint32_t splitArg = ps2xSplitCamStep(rdram, 1, &splitFn);\n      if (splitFn) { SET_GPR_U32(ctx, 4, splitArg); SET_GPR_U32(ctx, 5, 1u); SET_GPR_U32(ctx, 31, 0x233C90u); ctx->pc = splitFn;\n        if (!runtime->dispatchGuestBranch(rdram, ctx, splitFn, 0x233C8Cu, 0x233C90u, PS2Runtime::GuestBranchKind::DirectCall, "JAL")) return;\n        ctx->pc = 0x233C90u; goto label_233c90; } } // LOCAL PATCH (split camera after draw)\n'
n = 0
for ROOT in ('RootMain_0x233c30.cpp', 'entry_00233c7c_0x233c7c.cpp'):
    n += fair_hook(ROOT, 0x233C88, CAM_BEFORE, 'LOCAL PATCH (split camera before draw)')
    n += fair_hook(ROOT, 0x233C90, CAM_AFTER, 'LOCAL PATCH (split camera after draw)')
print('split camera rebuild hooks added:', n, '(0 = already done; 4 on a fresh runner)')

# ---- 22. (co-op) Player 2 (PS2X_COOP_P2=1, ps2_coop.cpp ps2xCoopSpawnStep): right after StageViewPlayer::Main has made
# player 1 (CPlayer::CPlayer, SetPlayerToStage, ApplyPlayerConfig), a second CPlayer is made the same way (pad 1, the same
# model data, a little to the side); the hook calls one guest function at a time and comes back to 0x2cc00c.
COOP_SPAWN = '    { extern void ps2xCoopSpawnStep(uint8_t *, uint32_t, uint32_t, uint32_t *); uint32_t coopCall[6] = {};\n      ps2xCoopSpawnStep(rdram, GPR_U32(ctx, 16), GPR_U32(ctx, 2), coopCall);\n      if (coopCall[0]) { SET_GPR_U32(ctx, 4, coopCall[1]); SET_GPR_U32(ctx, 5, coopCall[2]); SET_GPR_U32(ctx, 6, coopCall[3]); SET_GPR_U32(ctx, 7, coopCall[4]); SET_GPR_U32(ctx, 8, coopCall[5]);\n        SET_GPR_U32(ctx, 31, 0x2CC00Cu); ctx->pc = coopCall[0];\n        if (!runtime->dispatchGuestBranch(rdram, ctx, coopCall[0], 0x2CC004u, 0x2CC00Cu, PS2Runtime::GuestBranchKind::DirectCall, "JAL")) return;\n        ctx->pc = 0x2CC00Cu; goto label_2cc00c; } } // LOCAL PATCH (coop player 2 spawn)\n'
n = 0
for fname in ('Main__15StageViewPlayerFv_0x2cbf00.cpp', 'entry_002cbff0_0x2cbff0.cpp'):
    n += fair_hook(fname, 0x2CC00C, COOP_SPAWN, 'LOCAL PATCH (coop player 2 spawn)')
print('co-op player 2 spawn hooks added:', n, '(0 = already done; 2 on a fresh runner)')

# Player 2's camera: the game's camera run again for player 2 after pass A's ExecMain (ps2_coop.cpp ps2xCoopCamStep).
COOP_CAM = '    { extern void ps2xCoopCamStep(uint8_t *, uint32_t *); uint32_t camCall[3] = {}; ps2xCoopCamStep(rdram, camCall);\n      if (camCall[0]) { SET_GPR_U32(ctx, 4, camCall[1]); SET_GPR_U32(ctx, 5, camCall[2]); SET_GPR_U32(ctx, 31, 0x233C5Cu); ctx->pc = camCall[0];\n        if (!runtime->dispatchGuestBranch(rdram, ctx, camCall[0], 0x233C54u, 0x233C5Cu, PS2Runtime::GuestBranchKind::DirectCall, "JALR")) return;\n        ctx->pc = 0x233C5Cu; goto label_233c5c; } } // LOCAL PATCH (coop player 2 camera)\n'
print('co-op player 2 camera hook added:', fair_hook('RootMain_0x233c30.cpp', 0x233C5C, COOP_CAM, 'LOCAL PATCH (coop player 2 camera)'))

# ---- 23. (co-op) Enemies after both players (ps2_coop.cpp ps2xCoopTargetPlayer): MlTask::MainEntry notes the task whose
# Main / MainOut runs, RootMain clears it after ExecMain, and GetStagePlayer's answer is replaced by the nearer living
# player for world characters (a player's own tasks get that player). Plus the door debug log (PS2X_DOOR_LOG).
import os as _os
def hook_all(files, pc, code, marker):
    k = 0
    for fname in files:
        if ('// 0x%x: ' % pc) in read(_os.path.join(D, fname)):
            k += fair_hook(fname, pc, code, marker)
    return k
n = 0
ME = ['MainEntry__6MlTaskFv_0x3bc690.cpp'] + [f for f in _os.listdir(D) if f.startswith('entry_003bc6') or f.startswith('entry_003bc7')]
n += hook_all(ME, 0x3BC6E8, '    { extern void ps2xCoopNoteTask(uint32_t); ps2xCoopNoteTask(GPR_U32(ctx, 16)); } // LOCAL PATCH (coop task main)' + chr(10), 'LOCAL PATCH (coop task main)')
n += hook_all(ME, 0x3BC73C, '    { extern void ps2xCoopNoteTask(uint32_t); ps2xCoopNoteTask(GPR_U32(ctx, 16)); } // LOCAL PATCH (coop task mainout)' + chr(10), 'LOCAL PATCH (coop task mainout)')
n += fair_hook('RootMain_0x233c30.cpp', 0x233C5C, '    { extern void ps2xCoopNoteTask(uint32_t); ps2xCoopNoteTask(0u); } // LOCAL PATCH (coop task none)' + chr(10), 'LOCAL PATCH (coop task none)')
n += hook_all(['GetStagePlayer__Fv_0x2d92c0.cpp', 'entry_002d92f0_0x2d92f0.cpp'], 0x2D92F4, '    { extern uint32_t ps2xCoopTargetPlayer(uint8_t *, uint32_t); SET_GPR_U64(ctx, 2, (uint64_t)(int64_t)(int32_t)ps2xCoopTargetPlayer(rdram, GPR_U32(ctx, 2))); } // LOCAL PATCH (coop target player)' + chr(10), 'LOCAL PATCH (coop target player)')
n += fair_hook('Main__7PutDoorFv_0x2fc790.cpp', 0x2FC790, '    { extern void ps2xDoorLog(uint8_t *, uint32_t); ps2xDoorLog(rdram, GPR_U32(ctx, 4)); } // LOCAL PATCH (door log)' + chr(10), 'LOCAL PATCH (door log)')
print('co-op targeting hooks added:', n, '(0 = already done; 7 on a fresh runner)')

# ---- 24. (co-op) Player 2's own model (green scarf): a copy of Hotsuma's model file is kept just before player 1's
# MlMultiModelData::Load (StageViewPlayer::Main 0x2cbfac); ps2_coop.cpp loads it again for player 2 with the scarf's red
# and green swapped. PS2X_MODEL_LOG=1 logs the file.
n = 0
for fname in ('Main__15StageViewPlayerFv_0x2cbf00.cpp', 'entry_002cbfa8_0x2cbfa8.cpp'):
    n += fair_hook(fname, 0x2CBFAC, '    { extern void ps2xCoopModelLog(uint8_t *, uint32_t); ps2xCoopModelLog(rdram, GPR_U32(ctx, 16)); extern void ps2xCoopModelSnapshot(uint8_t *, uint32_t); ps2xCoopModelSnapshot(rdram, GPR_U32(ctx, 16)); } // LOCAL PATCH (coop model log)' + chr(10), 'LOCAL PATCH (coop model log)')
print('co-op model copy hooks added:', n, '(0 = already done; 2 on a fresh runner)')

# ---- 25. (co-op) Aggro (an enemy a player hurts turns on that player: CEnemyBase::CollisionCallDamage 0x25c990) and the
# test logs: co-op status (both players' health, enemy target picks: PS2X_COOP_LOG), walls (DestroyBase::ChceckEnemy) and
# magic barriers (PutKekkaiObject2::Main) for PS2X_DOOR_LOG.
n = 0
n += hook_all([f for f in _os.listdir(D) if f.startswith('CollisionCallDamage__10CEnemyBase')], 0x25C990, '    { extern void ps2xCoopEnemyHit(uint8_t *, uint32_t, uint32_t); ps2xCoopEnemyHit(rdram, GPR_U32(ctx, 4), GPR_U32(ctx, 5)); } // LOCAL PATCH (coop aggro)' + chr(10), 'LOCAL PATCH (coop aggro)')
n += fair_hook('RootMain_0x233c30.cpp', 0x233C5C, '    { extern void ps2xCoopStatusLog(uint8_t *); ps2xCoopStatusLog(rdram); } // LOCAL PATCH (coop status log)' + chr(10), 'LOCAL PATCH (coop status log)')
n += hook_all([f for f in _os.listdir(D) if f.startswith('ChceckEnemy__11DestroyBase') or f.startswith('entry_002fb06')], 0x2FB06C, '    { extern void ps2xWallLog(uint8_t *, uint32_t, uint32_t); ps2xWallLog(rdram, GPR_U32(ctx, 16), GPR_U32(ctx, 2)); } // LOCAL PATCH (wall log)' + chr(10), 'LOCAL PATCH (wall log)')
n += hook_all([f for f in _os.listdir(D) if f.startswith('Main__16PutKekkaiObject2')], 0x2E4680, '    { extern void ps2xKekkaiLog(uint8_t *, uint32_t); ps2xKekkaiLog(rdram, GPR_U32(ctx, 4)); } // LOCAL PATCH (kekkai log)' + chr(10), 'LOCAL PATCH (kekkai log)')
print('co-op aggro + log hooks added:', n, '(0 = already done; 4 on a fresh runner)')

# ---- 26. (co-op) Steady picture mode: a one-view frame showing player 2 draws its stage in its own ExecPost, so player
# 2's camera goes back after ExecPost (ps2_coop.cpp ps2xSplitCamStep after = 2).
CAM_AFTER_POST = '    { extern uint32_t ps2xSplitCamStep(uint8_t *, int, uint32_t *); uint32_t splitFn = 0; const uint32_t splitArg = ps2xSplitCamStep(rdram, 2, &splitFn);\n      if (splitFn) { SET_GPR_U32(ctx, 4, splitArg); SET_GPR_U32(ctx, 5, 1u); SET_GPR_U32(ctx, 31, 0x233CA4u); ctx->pc = splitFn;\n        if (!runtime->dispatchGuestBranch(rdram, ctx, splitFn, 0x233CA0u, 0x233CA4u, PS2Runtime::GuestBranchKind::DirectCall, "JAL")) return;\n        ctx->pc = 0x233CA4u; goto label_233ca4; } } // LOCAL PATCH (split camera after post)\n'
n = 0
for ROOT in ('RootMain_0x233c30.cpp', 'entry_00233c7c_0x233c7c.cpp'):
    n += fair_hook(ROOT, 0x233CA4, CAM_AFTER_POST, 'LOCAL PATCH (split camera after post)')
print('split camera after-post hooks added:', n, '(0 = already done; 2 on a fresh runner)')

# ---- 27. (co-op) Enemy areas wake up for either player: EcGenerate::CheckIn's area test (CheckGenerateCol) is asked
# again with player 2's position when player 1's point is outside (ps2_coop.cpp ps2xCoopAreaRetry).
def coop_area_code(pc):
    return ('    { extern uint32_t ps2xCoopAreaRetry(uint8_t *, uint32_t); const uint32_t p2Point = ps2xCoopAreaRetry(rdram, GPR_U32(ctx, 2));' + chr(10) +
            '      if (p2Point) { SET_GPR_U32(ctx, 4, GPR_U32(ctx, 29) + 0x50u); SET_GPR_U32(ctx, 5, p2Point);' + chr(10) +
            '        { const float radius = 3.0f; std::memcpy(&ctx->f[12], &radius, sizeof(radius)); }' + chr(10) +
            '        SET_GPR_U32(ctx, 31, 0x%Xu); ctx->pc = 0x2D6D60u;' % pc + chr(10) +
            '        if (!runtime->dispatchGuestBranch(rdram, ctx, 0x2D6D60u, 0x%Xu, 0x%Xu, PS2Runtime::GuestBranchKind::DirectCall, "JAL")) return;' % (pc - 8, pc) + chr(10) +
            '        ctx->pc = 0x%Xu; goto label_%x; } } // LOCAL PATCH (coop area for player 2)' % (pc, pc) + chr(10))
n = 0
for pc in (0x2D627C, 0x2D62B4, 0x2D6304):
    for fname in ['ps2__CheckIn__10EcGenerateFv_0x2d61d0.cpp'] + [f for f in _os.listdir(D) if f.startswith('entry_002d62') or f.startswith('entry_002d63')]:
        raw = read(_os.path.join(D, fname))
        if ('// 0x%x: ' % pc) in raw and ('label_%x:' % pc) in raw and ('goto label_%x; } } // LOCAL PATCH (coop area' % pc) not in raw:
            n += fair_hook(fname, pc, coop_area_code(pc), 'goto label_%x; } } // LOCAL PATCH (coop area' % pc)
print('co-op area hooks added:', n)

# ---- 28. (co-op) Double TATE (ps2_coop.cpp ps2xCoopTateOther). CStageChara::Main starts the TATE finish for THE player
# only: jal StartBeKilled__7CPlayer (0x2d7604, returns to 0x2d760c), and ends it with jal EndBeKilled__7CPlayer (0x2d768c,
# returns to 0x2d7694; also in the entry copy entry_002d764c). Right after each, the same function is called for the other
# player (s2 = CStageChara, s3 = the TATE level). The callee keeps the s registers; the code after both points sets its
# own a0 / a1 again.
def _tate_call(target, call_pc, back, phase, args):
    return ('    { extern uint32_t ps2xCoopTateOther(uint8_t *, uint32_t, int); // LOCAL PATCH (co-op double TATE %d)' % phase + chr(10) +
            '      const uint32_t other = ps2xCoopTateOther(rdram, READ32(ADD32(GPR_U32(ctx, 18), 0x3D0)), %d);' % phase + chr(10) +
            '      if (other) {' + chr(10) +
            '        SET_GPR_U32(ctx, 4, other);' + args + ' SET_GPR_U32(ctx, 31, 0x%Xu); ctx->pc = 0x%Xu;' % (back, target) + chr(10) +
            '        if (!runtime->dispatchGuestBranch(rdram, ctx, 0x%Xu, 0x%Xu, 0x%Xu, PS2Runtime::GuestBranchKind::DirectCall, "JAL")) return;' % (target, call_pc, back) + chr(10) +
            '      } }' + chr(10))
n = 0
n += fair_hook('Main__11CStageCharaFv_0x2d7550.cpp', 0x2D760C,
               _tate_call(0x24CB60, 0x2D7604, 0x2D760C, 0, ' SET_GPR_U32(ctx, 5, GPR_U32(ctx, 19));'),
               'LOCAL PATCH (co-op double TATE 0)')
for fname in ('Main__11CStageCharaFv_0x2d7550.cpp', 'entry_002d764c_0x2d764c.cpp'):
    n += fair_hook(fname, 0x2D7694, _tate_call(0x24CCA0, 0x2D768C, 0x2D7694, 1, ''), 'LOCAL PATCH (co-op double TATE 1)')
print('co-op double TATE hooks added:', n, '(0 = already done; 3 on a fresh runner)')

# ---- 28b. (co-op test) PS2X_COOP_TEST_TATE (ps2_coop.cpp ps2xCoopTestTate): a forced TATE for scripted tests. Before the
# start check reads +0x1ec (0x2d758c) the flag may be set; the two kill-chain levels it reads (v0 at 0x2d75c4 / 0x2d75ec)
# can be raised to 2. Nothing changes unless the variable is set.
n = 0
n += fair_hook('Main__11CStageCharaFv_0x2d7550.cpp', 0x2D758C,
               '    { extern int ps2xCoopTestTate(uint8_t *, uint32_t, int, int); ps2xCoopTestTate(rdram, GPR_U32(ctx, 18), 0, 0); } // LOCAL PATCH (co-op test TATE a)' + chr(10),
               'LOCAL PATCH (co-op test TATE a)')
for pc, tag in ((0x2D75C4, 'b'), (0x2D75EC, 'c')):
    n += fair_hook('Main__11CStageCharaFv_0x2d7550.cpp', pc,
                   '    { extern int ps2xCoopTestTate(uint8_t *, uint32_t, int, int); SET_GPR_U32(ctx, 2, (uint32_t)ps2xCoopTestTate(rdram, GPR_U32(ctx, 18), 1, (int)(GPR_U32(ctx, 2) & 0xFFu))); } // LOCAL PATCH (co-op test TATE %s)' % tag + chr(10),
                   'LOCAL PATCH (co-op test TATE %s)' % tag)
print('co-op test TATE hooks added:', n, '(0 = already done; 3 on a fresh runner)')

# ---- 29. (co-op) Enemy registry + players destroyed (ps2_coop.cpp). CEnemyBase::CEnemyBase (0x2592a0) and
# ~CEnemyBase (0x259380), which every enemy and boss goes through, record / drop the object (a0), so the nearest-player
# redirect only ever applies to enemies (floors and map objects keep THE player). CPlayer::~CPlayer (0x24a580) clears
# the co-op record of a destroyed player, so a Retry or a new stage always makes a new player 2.
n = 0
n += fair_hook('ps2___ct__10CEnemyBaseFPC7IzPointPC10IzRotationP16MlMultiModelDataiii_0x2592a0.cpp', 0x2592A0,
               '    { extern void ps2xCoopEnemyMade(uint32_t); ps2xCoopEnemyMade(GPR_U32(ctx, 4)); } // LOCAL PATCH (co-op enemy made)' + chr(10),
               'LOCAL PATCH (co-op enemy made)')
n += fair_hook('ps2___dt__10CEnemyBaseFv_0x259380.cpp', 0x259380,
               '    { extern void ps2xCoopEnemyGone(uint32_t); ps2xCoopEnemyGone(GPR_U32(ctx, 4)); } // LOCAL PATCH (co-op enemy gone)' + chr(10),
               'LOCAL PATCH (co-op enemy gone)')
n += fair_hook('ps2___dt__7CPlayerFv_0x24a580.cpp', 0x24A580,
               '    { extern void ps2xCoopPlayerGone(uint8_t *, uint32_t); ps2xCoopPlayerGone(rdram, GPR_U32(ctx, 4)); } // LOCAL PATCH (co-op player gone)' + chr(10),
               'LOCAL PATCH (co-op player gone)')
print('co-op enemy registry / player gone hooks added:', n, '(0 = already done; 3 on a fresh runner)')

# ---- 29b. (co-op) StageViewPlayer::~StageViewPlayer (0x2cbdd0) frees player 1's model file and model data; player 2's
# copies of them (ps2_coop.cpp ps2xCoopSpawnStep) are queued then and freed by the next spawn (no heap left behind on a
# Retry or a new stage).
n = fair_hook('ps2___dt__15StageViewPlayerFv_0x2cbdd0.cpp', 0x2CBDD0,
              '    { extern void ps2xCoopViewGone(uint32_t); ps2xCoopViewGone(GPR_U32(ctx, 4)); } // LOCAL PATCH (co-op view gone)' + chr(10),
              'LOCAL PATCH (co-op view gone)')
print('co-op view gone hook added:', n, '(0 = already done; 1 on a fresh runner)')

# ---- 29c. (co-op) Player 2's model copies freed in ~StageViewPlayer, just after player 1's model (the return point
# 0x2cbe48 of its MlMultiModelData destructor call): ps2xCoopViewFreeStep hands one guest call at a time (destructor,
# then free), each returning to this same point, which runs the hook again. (Retry froze: the copies were never freed.)
VIEW_FREE = ('    { extern void ps2xCoopViewFreeStep(uint32_t *, uint32_t *, uint32_t *); uint32_t vfFn = 0, vfA0 = 0, vfA1 = 0;' + chr(10) +
             '      ps2xCoopViewFreeStep(&vfFn, &vfA0, &vfA1);' + chr(10) +
             '      if (vfFn) { SET_GPR_U32(ctx, 4, vfA0); SET_GPR_U32(ctx, 5, vfA1); SET_GPR_U32(ctx, 31, 0x2CBE48u); ctx->pc = vfFn;' + chr(10) +
             '        if (!runtime->dispatchGuestBranch(rdram, ctx, vfFn, 0x2CBE40u, 0x2CBE48u, PS2Runtime::GuestBranchKind::DirectCall, "JAL")) return;' + chr(10) +
             '        ctx->pc = 0x2CBE48u; goto label_2cbe48; } } // LOCAL PATCH (co-op view free)' + chr(10))
n = fair_hook('ps2___dt__15StageViewPlayerFv_0x2cbdd0.cpp', 0x2CBE48, VIEW_FREE, 'LOCAL PATCH (co-op view free)')
print('co-op view free hook added:', n, '(0 = already done; 1 on a fresh runner)')

# ---- 29d. (co-op) CPlayer::MainOutControlLand (0x24bb50): only THE player hands its floor attribute and place to
# StageCntl (ps2_coop.cpp ps2xCoopLandWrite); player 2's floor used to replace player 1's every frame, so the area exit
# (floor attribute 3) was never seen and both players fell to their death at the end of an area.
n = fair_hook('MainOutControlLand__7CPlayerFv_0x24bb50.cpp', 0x24BB60,
              '    { extern bool ps2xCoopLandWrite(uint8_t *, uint32_t); if (!ps2xCoopLandWrite(rdram, GPR_U32(ctx, 16))) { ctx->pc = 0x24BB70u; goto label_24bb70; } } // LOCAL PATCH (co-op land write)' + chr(10),
              'LOCAL PATCH (co-op land write)')
print('co-op land write hook added:', n, '(0 = already done; 1 on a fresh runner)')

# ---- 29e. (co-op) TATE by who earned it (ps2_coop.cpp ps2xCoopTateBegin): kills counted per player at AddEnemyKilled
# (0x24dd28, hitting CPlayer in s5), forgotten at _clearEnemyKilled (0x2d84f0); at the TATE start (0x2d75f0, CStageChara in
# s2) the solo / both decision; at 0x2d769c (after the TATE end) THE player put back.
n = 0
for fname in ('CollisionCallHit__7CPlayerFP14SCollisionData_0x24d920.cpp', 'entry_0024dd28_0x24dd28.cpp'):
    n += fair_hook(fname, 0x24DD28, '    { extern void ps2xCoopNoteKill(uint32_t); ps2xCoopNoteKill(GPR_U32(ctx, 21)); } // LOCAL PATCH (co-op TATE kill)' + chr(10),
                   'LOCAL PATCH (co-op TATE kill)')
n += fair_hook('_clearEnemyKilled__11CStageCharaFv_0x2d84f0.cpp', 0x2D84F0,
               '    { extern void ps2xCoopKillsCleared(); ps2xCoopKillsCleared(); } // LOCAL PATCH (co-op TATE kills cleared)' + chr(10),
               'LOCAL PATCH (co-op TATE kills cleared)')
n += fair_hook('Main__11CStageCharaFv_0x2d7550.cpp', 0x2D75F0,
               '    { extern void ps2xCoopTateBegin(uint8_t *, uint32_t); ps2xCoopTateBegin(rdram, GPR_U32(ctx, 18)); } // LOCAL PATCH (co-op TATE begin)' + chr(10),
               'LOCAL PATCH (co-op TATE begin)')
for fname in ('Main__11CStageCharaFv_0x2d7550.cpp', 'entry_002d769c_0x2d769c.cpp'):
    n += fair_hook(fname, 0x2D769C, '    { extern void ps2xCoopTateEnd(uint8_t *, uint32_t); ps2xCoopTateEnd(rdram, GPR_U32(ctx, 18)); } // LOCAL PATCH (co-op TATE end)' + chr(10),
                   'LOCAL PATCH (co-op TATE end)')
print('co-op TATE solo hooks added:', n, '(0 = already done; 6 on a fresh runner)')

# ---- 29f. (co-op) The scroll's pop-out (VanishEffect / VanishEffects Draw) only in the half of the player whose HUD
# made it (ps2_coop.cpp ps2xCoopHudTaskHidden; a0 = the effect task).
n = 0
for fname, pc in (('Draw__12VanishEffectFv_0x3db870.cpp', 0x3DB870), ('Draw__13VanishEffectsFv_0x3dba70.cpp', 0x3DBA70)):
    n += fair_hook(fname, pc, '    { extern bool ps2xCoopHudTaskHidden(uint8_t *, uint32_t); if (ps2xCoopHudTaskHidden(rdram, GPR_U32(ctx, 4))) { extern void ps2xHud2DLeave(); ps2xHud2DLeave(); ctx->pc = GPR_U32(ctx, 31); return; } } // LOCAL PATCH (co-op vanish owner)' + chr(10),
                   'LOCAL PATCH (co-op vanish owner)')
print('co-op vanish owner hooks added:', n, '(0 = already done; 2 on a fresh runner)')

# ---- 29g. (co-op) Pick-ups go to the nearest standing player (ps2_coop.cpp ps2xCoopItemPlayer): CItemHealBase::Main,
# just after GetStagePlayer returns (0x2b9868, item in s0).
n = fair_hook('Main__13CItemHealBaseFv_0x2b9850.cpp', 0x2B9868,
              '    { extern uint32_t ps2xCoopItemPlayer(uint8_t *, uint32_t, uint32_t); SET_GPR_U32(ctx, 2, ps2xCoopItemPlayer(rdram, GPR_U32(ctx, 2), GPR_U32(ctx, 16))); } // LOCAL PATCH (co-op item player)' + chr(10),
              'LOCAL PATCH (co-op item player)')
print('co-op item player hook added:', n, '(0 = already done; 1 on a fresh runner)')

# ---- 29h. (co-op) Each HUD shows its own player (ps2_coop.cpp ps2xCoopHudPlayer): v0 after GetStagePlayer replaced in
# DrawPlayerInfo::DrawOut (0x3dab5c, HUD in s3), DrawMakimono::Main (0x3d8f44, s0), DrawMakimono::SetRollNum (0x3d91b0, s3).
n = 0
for fname, pc, reg in (('DrawOut__14DrawPlayerInfoFv_0x3dab20.cpp', 0x3DAB5C, 19), ('entry_003dab54_0x3dab54.cpp', 0x3DAB5C, 19),
                       ('Main__12DrawMakimonoFv_0x3d8f10.cpp', 0x3D8F44, 16),
                       ('SetRollNum__12DrawMakimonoFi_0x3d9170.cpp', 0x3D91B0, 19), ('entry_003d919c_0x3d919c.cpp', 0x3D91B0, 19)):
    if not os.path.exists(os.path.join(D, fname)):
        print('co-op HUD player: no', fname)
        continue
    n += fair_hook(fname, pc, '    { extern uint32_t ps2xCoopHudPlayer(uint8_t *, uint32_t, uint32_t); SET_GPR_U32(ctx, 2, ps2xCoopHudPlayer(rdram, GPR_U32(ctx, %d), GPR_U32(ctx, 2))); } // LOCAL PATCH (co-op HUD player)' % reg + chr(10),
                   'LOCAL PATCH (co-op HUD player)')
print('co-op HUD player hooks added:', n)

# ---- 29i. (co-op) Player 2's own TATE in player 2's half (ps2_coop.cpp ps2xCoopTatePlayer / ps2xCoopCamTateSkip):
# CPlayer Start/Process/EndBeKilled entries (0x24cb60 / 0x24cd70 / 0x24cca0) redirect player 1 -> 2; the stage camera's
# CCameraControl Start/Process/EndBeKilled (0x251050 / 0x251330 / 0x2512d0) are skipped then (made in player 2's run).
n = 0
for fname, pc in (('StartBeKilled__7CPlayerF13BeKilledLevel_0x24cb60.cpp', 0x24CB60), ('ProcessBeKilled__7CPlayerFv_0x24cd70.cpp', 0x24CD70),
                  ('EndBeKilled__7CPlayerFv_0x24cca0.cpp', 0x24CCA0)):
    n += fair_hook(fname, pc, '    { extern uint32_t ps2xCoopTatePlayer(uint32_t); SET_GPR_U32(ctx, 4, ps2xCoopTatePlayer(GPR_U32(ctx, 4))); } // LOCAL PATCH (co-op TATE player)' + chr(10),
                   'LOCAL PATCH (co-op TATE player)')
for fname, pc, what in (('StartBeKilled__14CCameraControlF13BeKilledLevel_0x251050.cpp', 0x251050, 0), ('ProcessBeKilled__14CCameraControlFv_0x251330.cpp', 0x251330, 1),
                        ('EndBeKilled__14CCameraControlFv_0x2512d0.cpp', 0x2512D0, 2)):
    n += fair_hook(fname, pc, '    { extern bool ps2xCoopCamTateSkip(int, uint32_t); if (ps2xCoopCamTateSkip(%d, GPR_U32(ctx, 5))) { ctx->pc = GPR_U32(ctx, 31); return; } } // LOCAL PATCH (co-op TATE camera)' % what + chr(10),
                   'LOCAL PATCH (co-op TATE camera)')
print('co-op player 2 TATE hooks added:', n, '(0 = already done; 6 on a fresh runner)')

# ---- 29j. (co-op) Scenery and the other pick-ups measure from the nearest standing player (ps2_coop.cpp
# ps2xCoopNearestPlayerTo): GM_ObjectBase::Main (0x2e7974, object s0, position +0xe0), GM_Item::Main (0x2f2f94, s0, +0x90),
# GM_Item2::Main (0x2f3554, s0, +0xe0).
n = 0
for fname, pc, off in (('Main__13GM_ObjectBaseFv_0x2e7950.cpp', 0x2E7974, 0xE0), ('Main__7GM_ItemFv_0x2f2f80.cpp', 0x2F2F94, 0x90),
                       ('Main__8GM_Item2Fv_0x2f3540.cpp', 0x2F3554, 0xA0)):
    n += fair_hook(fname, pc, '    { extern uint32_t ps2xCoopNearestPlayerTo(uint8_t *, uint32_t, uint32_t, uint32_t); SET_GPR_U32(ctx, 2, ps2xCoopNearestPlayerTo(rdram, GPR_U32(ctx, 2), GPR_U32(ctx, 16), 0x%Xu)); } // LOCAL PATCH (co-op nearest player)' % off + chr(10),
                   'LOCAL PATCH (co-op nearest player)')
print('co-op nearest player hooks added:', n, '(0 = already done; 3 on a fresh runner)')

# ---- 29k. (co-op) Touch reactions take the player who touched (ps2_coop.cpp ps2xCoopTouchPlayer; SColMvParam in s1):
# DestroyBase (0x2fafbc), PutRakkaYuka (0x3095cc), PutWaterFall (0x2f249c).
n = 0
for fname, pc in (('CallBodyTouch__11DestroyBaseFP11SColMvParam_0x2fafa0.cpp', 0x2FAFBC),
                  ('CallUnderTouch__12PutRakkaYukaFP11SColMvParam_0x3095b0.cpp', 0x3095CC),
                  ('CallBodyTouch__12PutWaterFallFP11SColMvParam_0x2f2480.cpp', 0x2F249C)):
    n += fair_hook(fname, pc, '    { extern uint32_t ps2xCoopTouchPlayer(uint8_t *, uint32_t, uint32_t); SET_GPR_U32(ctx, 2, ps2xCoopTouchPlayer(rdram, GPR_U32(ctx, 2), GPR_U32(ctx, 17))); } // LOCAL PATCH (co-op touch player)' + chr(10),
                   'LOCAL PATCH (co-op touch player)')
print('co-op touch player hooks added:', n, '(0 = already done; 3 on a fresh runner)')

# ---- 29l. (co-op) Map pieces and objects in sight from either player (ps2_coop.cpp ps2xCoopSightStep): after
# StageCntl::Main's _CheckSightCol (return point 0x2d2a8c, guest calls one at a time back to it), AndStatusAll(~4) skipped
# while player 2's sight is added (CStageMapRoot::AndStatusAll entry 0x2ba5c0, mask in a1), and CheckAreaObjectDraw's
# compare (0x2ca3e4: object's area id s0, current v0) accepts player 2's area.
SIGHT = ('    { extern void ps2xCoopSightStep(uint8_t *, uint32_t *); uint32_t sightCall[3] = {}; ps2xCoopSightStep(rdram, sightCall);' + chr(10) +
         '      if (sightCall[0]) { SET_GPR_U32(ctx, 4, sightCall[1]); SET_GPR_U32(ctx, 5, sightCall[2]); SET_GPR_U32(ctx, 31, 0x2D2A8Cu); ctx->pc = sightCall[0];' + chr(10) +
         '        if (!runtime->dispatchGuestBranch(rdram, ctx, sightCall[0], 0x2D2A84u, 0x2D2A8Cu, PS2Runtime::GuestBranchKind::DirectCall, "JAL")) return;' + chr(10) +
         '        ctx->pc = 0x2D2A8Cu; goto label_2d2a8c; } } // LOCAL PATCH (co-op sight)' + chr(10))
n = 0
for fname in ('Main__9StageCntlFv_0x2d2760.cpp', 'entry_002d2a84_0x2d2a84.cpp'):
    n += fair_hook(fname, 0x2D2A8C, SIGHT, 'LOCAL PATCH (co-op sight)')
n += fair_hook('AndStatusAll__13CStageMapRootFUi_0x2ba5c0.cpp', 0x2BA5C0,
               '    { extern bool ps2xCoopSightNoClear(uint32_t); if (ps2xCoopSightNoClear(GPR_U32(ctx, 5))) { ctx->pc = GPR_U32(ctx, 31); return; } } // LOCAL PATCH (co-op sight keep)' + chr(10),
               'LOCAL PATCH (co-op sight keep)')
for fname in ('CheckAreaObjectDraw__12CStageObjectFUi_0x2ca3c0.cpp', 'entry_002ca39c_0x2ca39c.cpp'):
    if os.path.exists(os.path.join(D, fname)) and '// 0x2ca3e4:' in read(os.path.join(D, fname)):
        n += fair_hook(fname, 0x2CA3E4,
                       '    { extern uint32_t ps2xCoopObjSightFor(uint32_t, uint32_t); SET_GPR_U32(ctx, 2, ps2xCoopObjSightFor(GPR_U32(ctx, 16), GPR_U32(ctx, 2))); } // LOCAL PATCH (co-op object sight)' + chr(10),
                       'LOCAL PATCH (co-op object sight)')
print('co-op sight hooks added:', n)
n = fair_hook('OrStatusAll__13CStageMapRootFUi_0x2ba620.cpp', 0x2BA620,
              '    { extern bool ps2xCoopSightNoClear(uint32_t); if (ps2xCoopSightNoClear(GPR_U32(ctx, 5))) { ctx->pc = GPR_U32(ctx, 31); return; } } // LOCAL PATCH (co-op floors keep)' + chr(10),
              'LOCAL PATCH (co-op floors keep)')
print('co-op floors keep hook added:', n)

# ---- 29m. (co-op) The health ring (DrawHPInfo::Main 0x2f4f00, s0) and the slash gauge (DrawSLASHInfo::TukiExec 0x2f8448,
# s0) show their HUD's own player (ps2xCoopHudPlayer); the ground effects after the approach check go to the player whose
# check it is (scolCheckApproach 0x2c7d30, SCollisionData in s2: ps2xCoopApproachOwner).
n = 0
for fname in ('Main__10DrawHPInfoFv_0x2f4e40.cpp', 'entry_002f4eec_0x2f4eec.cpp'):
    n += fair_hook(fname, 0x2F4F00, '    { extern uint32_t ps2xCoopHudPlayer(uint8_t *, uint32_t, uint32_t); SET_GPR_U32(ctx, 2, ps2xCoopHudPlayer(rdram, GPR_U32(ctx, 16), GPR_U32(ctx, 2))); } // LOCAL PATCH (co-op HUD player)' + chr(10),
                   'LOCAL PATCH (co-op HUD player)')
for fname in ('TukiExec__13DrawSLASHInfoFv_0x2f83f0.cpp', 'caseD_1_0x2f8440.cpp'):
    n += fair_hook(fname, 0x2F8448, '    { extern uint32_t ps2xCoopHudPlayer(uint8_t *, uint32_t, uint32_t); SET_GPR_U32(ctx, 2, ps2xCoopHudPlayer(rdram, GPR_U32(ctx, 16), GPR_U32(ctx, 2))); } // LOCAL PATCH (co-op HUD player)' + chr(10),
                   'LOCAL PATCH (co-op HUD player)')
for fname in ('scolCheckApproach_0x2c7cb0.cpp', 'entry_002c7d24_0x2c7d24.cpp'):
    n += fair_hook(fname, 0x2C7D30, '    { extern uint32_t ps2xCoopApproachOwner(uint8_t *, uint32_t, uint32_t); SET_GPR_U32(ctx, 2, ps2xCoopApproachOwner(rdram, GPR_U32(ctx, 2), GPR_U32(ctx, 18))); } // LOCAL PATCH (co-op approach owner)' + chr(10),
                   'LOCAL PATCH (co-op approach owner)')
print('co-op HP / slash / approach hooks added:', n, '(0 = already done; 6 on a fresh runner)')
n = fair_hook('SetScoreSpellStock__11CStageCharaFi_0x24aeb0.cpp', 0x24AEB0,
              '    { extern bool ps2xCoopSkipScoreSpell(uint32_t); if (ps2xCoopSkipScoreSpell(GPR_U32(ctx, 17))) { ctx->pc = GPR_U32(ctx, 31); return; } } // LOCAL PATCH (co-op score scrolls)' + chr(10),
              'LOCAL PATCH (co-op score scrolls)')
print('co-op score scrolls hook added:', n)

# ---- 29n. (co-op) An enemy's "is the player locked on me?" (CTargetBase::CheckLockedFromPlayer 0x2ecdd0, a virtual of
# every enemy) asks both players (ps2xCoopLockedFromPlayer; 2 = not co-op: the game's own code runs).
n = fair_hook('CheckLockedFromPlayer__11CTargetBaseFv_0x2ecdd0.cpp', 0x2ECDD0,
              '    { extern uint32_t ps2xCoopLockedFromPlayer(uint8_t *, uint32_t); const uint32_t lk = ps2xCoopLockedFromPlayer(rdram, GPR_U32(ctx, 4)); if (lk != 2u) { SET_GPR_U32(ctx, 2, lk); ctx->pc = GPR_U32(ctx, 31); return; } } // LOCAL PATCH (co-op lock-on)' + chr(10),
              'LOCAL PATCH (co-op lock-on)')
print('co-op lock-on hook added:', n)

# ---- 29o. (co-op) Hit effects at the player who hit (the hit point a1 noted at entry, the player nearest it after
# GetStagePlayer); a bullet's hit sound by the player nearest it; mist / spark / petal emitters take the players in turn
# while the screen is split (ps2_coop.cpp ps2xCoopNoteHitPoint / ps2xCoopHitPlayer / ps2xCoopEmitterPlayer).
NOTE_HIT = '    { extern void ps2xCoopNoteHitPoint(uint32_t); ps2xCoopNoteHitPoint(GPR_U32(ctx, 5)); } // LOCAL PATCH (co-op hit point)' + chr(10)
HIT_PLAYER = '    { extern uint32_t ps2xCoopHitPlayer(uint8_t *, uint32_t); SET_GPR_U32(ctx, 2, ps2xCoopHitPlayer(rdram, GPR_U32(ctx, 2))); } // LOCAL PATCH (co-op hit player)' + chr(10)
n = 0
for fname, entry, after in (
        ('_callFunctionDamageEffect__6CEc212FP7IzPointP10SPowerData10AngleCross_0x386d50.cpp', 0x386D50, 0x386D80),
        ('_callFunctionDamageEffect__6CEc214FP7IzPointP10SPowerData10AngleCross_0x3de480.cpp', 0x3DE480, 0x3DE4B0),
        ('_callFunctionDamageEffect__6CEc400FP7IzPointP10SPowerData10AngleCross_0x38d2f0.cpp', 0x38D2F0, 0x38D318),
        ('_callFunctionDamageEffect__6CEc480FP7IzPointP10SPowerData10AngleCross_0x3dd050.cpp', 0x3DD050, 0x3DD078),
        ('_callFunctionDamageEffect__15EaMa3ATaskEnemyFP7IzPointP10SPowerData10AngleCross_0x3e7820.cpp', 0x3E7820, 0x3E7848)):
    n += fair_hook(fname, entry, NOTE_HIT, 'LOCAL PATCH (co-op hit point)')
    n += fair_hook(fname, after, HIT_PLAYER, 'LOCAL PATCH (co-op hit player)')
n += fair_hook('CreateHitEffect__12CEc20XBulletFv_0x2dfc30.cpp', 0x2DFC44,
               '    { extern uint32_t ps2xCoopNearestPlayerTo(uint8_t *, uint32_t, uint32_t, uint32_t); SET_GPR_U32(ctx, 2, ps2xCoopNearestPlayerTo(rdram, GPR_U32(ctx, 2), GPR_U32(ctx, 16), 0x3B0u)); } // LOCAL PATCH (co-op bullet hit)' + chr(10),
               'LOCAL PATCH (co-op bullet hit)')
for fname, after, reg in (('Main__7PutMistFv_0x2e14f0.cpp', 0x2E1508, 17),
                          ('Main__8PutSparkFv_0x2e22c0.cpp', 0x2E22E4, 16),
                          ('Main__9PutSAKURAFv_0x2e3270.cpp', 0x2E3294, 16)):
    n += fair_hook(fname, after,
                   '    { extern uint32_t ps2xCoopEmitterPlayer(uint8_t *, uint32_t, uint32_t); SET_GPR_U32(ctx, 2, ps2xCoopEmitterPlayer(rdram, GPR_U32(ctx, 2), GPR_U32(ctx, %d))); } // LOCAL PATCH (co-op emitters)' % reg + chr(10),
                   'LOCAL PATCH (co-op emitters)')
print('co-op hit effect / emitter hooks added:', n, '(0 = already done; 14 on a fresh runner)')

# ---- 29q. (co-op) Player 2's lock-on searches from player 2 (ps2_coop.cpp ps2xCoopLockStep): MainControlLockon before the
# search (0x24ab58) and after it (0x24abf4), CPlayer in s1, CStageChara in s0; the enemies' CalculateWithPlayer run one at a
# time back to the same point.
def _lock_step(pc, point):
    return ('    { extern uint32_t ps2xCoopLockStep(uint8_t *, uint32_t, uint32_t, int, uint32_t *); uint32_t lockArg = 0;' + chr(10) +
            '      const uint32_t lockFn = ps2xCoopLockStep(rdram, GPR_U32(ctx, 17), GPR_U32(ctx, 16), %d, &lockArg);' % point + chr(10) +
            '      if (lockFn) { SET_GPR_U32(ctx, 4, lockArg); SET_GPR_U32(ctx, 31, 0x%Xu); ctx->pc = lockFn;' % pc + chr(10) +
            '        if (!runtime->dispatchGuestBranch(rdram, ctx, lockFn, 0x%Xu, 0x%Xu, PS2Runtime::GuestBranchKind::DirectCall, "JAL")) return;' % (pc, pc) + chr(10) +
            '        ctx->pc = 0x%Xu; goto label_%x; } } // LOCAL PATCH (co-op lock-on %d)' % (pc, pc, point) + chr(10))
n = 0
n += fair_hook('MainControlLockon__7CPlayerFi_0x24aa20.cpp', 0x24AB58, _lock_step(0x24AB58, 0), 'LOCAL PATCH (co-op lock-on 0)')
n += fair_hook('MainControlLockon__7CPlayerFi_0x24aa20.cpp', 0x24ABF4, _lock_step(0x24ABF4, 1), 'LOCAL PATCH (co-op lock-on 1)')
print('co-op lock-on search hooks added:', n, '(0 = already done; 2 on a fresh runner)')

# ---- 29r. (co-op) The attack auto-aim (GetReviseTarget: entry 0x24cad0 notes the player, search point 0x24cae4 with
# CStageChara in v0) and the lock marker (DrawControlNearNpcMarker 0x24c188, CPlayer s2, CStageChara v0) also search from
# their own player (ps2xCoopLockStep points 2 / 3); v0 is given back after the enemies are done.
def _lock_step_v0(pc, point, player_expr):
    return ('    { extern uint32_t ps2xCoopLockStep(uint8_t *, uint32_t, uint32_t, int, uint32_t *); extern uint32_t ps2xCoopRevisePlayer(); uint32_t lockArg = 0;' + chr(10) +
            '      const uint32_t lockFn = ps2xCoopLockStep(rdram, %s, GPR_U32(ctx, 2), %d, &lockArg);' % (player_expr, point) + chr(10) +
            '      if (lockFn) { SET_GPR_U32(ctx, 4, lockArg); SET_GPR_U32(ctx, 31, 0x%Xu); ctx->pc = lockFn;' % pc + chr(10) +
            '        if (!runtime->dispatchGuestBranch(rdram, ctx, lockFn, 0x%Xu, 0x%Xu, PS2Runtime::GuestBranchKind::DirectCall, "JAL")) return;' % (pc, pc) + chr(10) +
            '        ctx->pc = 0x%Xu; goto label_%x; }' % (pc, pc) + chr(10) +
            '      else if (lockArg) SET_GPR_U32(ctx, 2, lockArg); } // LOCAL PATCH (co-op lock-on %d)' % point + chr(10))
n = 0
n += fair_hook('GetReviseTarget__7CPlayerFv_0x24cad0.cpp', 0x24CAD0,
               '    { extern void ps2xCoopNoteRevisePlayer(uint32_t); ps2xCoopNoteRevisePlayer(GPR_U32(ctx, 4)); } // LOCAL PATCH (co-op revise player)' + chr(10),
               'LOCAL PATCH (co-op revise player)')
n += fair_hook('GetReviseTarget__7CPlayerFv_0x24cad0.cpp', 0x24CAE4, _lock_step_v0(0x24CAE4, 2, 'ps2xCoopRevisePlayer()'), 'LOCAL PATCH (co-op lock-on 2)')
n += fair_hook('DrawControlNearNpcMarker__7CPlayerFv_0x24c140.cpp', 0x24C188, _lock_step_v0(0x24C188, 3, 'GPR_U32(ctx, 18)'), 'LOCAL PATCH (co-op lock-on 3)')
print('co-op auto-aim / marker search hooks added:', n, '(0 = already done; 3 on a fresh runner)')

# ---- 29s. (co-op trace) every scroll added to a player (CPlayer::AddSpellStock entry 0x2b5930: player a0, count a1).
n = fair_hook('AddSpellStock__7CPlayerFi_0x2b5930.cpp', 0x2B5930,
              '    { extern void ps2xCoopTraceSpellStock(uint8_t *, uint32_t, uint32_t, uint32_t); ps2xCoopTraceSpellStock(rdram, GPR_U32(ctx, 4), GPR_U32(ctx, 5), GPR_U32(ctx, 31)); } // LOCAL PATCH (co-op spell trace)' + chr(10),
              'LOCAL PATCH (co-op spell trace)')
print('co-op spell trace hook added:', n)

# ---- 29p. (co-op trace) DrawMakimono::SetRollKind entry (0x3d94b0: scroll in a0, kind in a1, caller in ra): who keeps
# sliding the scrolls up and down (ps2xCoopTraceRollKind, at most 300 lines).
n = fair_hook('SetRollKind__12DrawMakimonoFi_0x3d94b0.cpp', 0x3D94B0,
              '    { extern void ps2xCoopTraceRollKind(uint8_t *, uint32_t, uint32_t, uint32_t); ps2xCoopTraceRollKind(rdram, GPR_U32(ctx, 4), GPR_U32(ctx, 5), GPR_U32(ctx, 31)); } // LOCAL PATCH (co-op scroll trace)' + chr(10),
              'LOCAL PATCH (co-op scroll trace)')
print('co-op scroll trace hook added:', n)

# ---- 29t. (co-op revive, 2026-12-02) a fallen player comes back (ps2_coop.cpp ps2xCoopReviveStep): at CPlayer::Main's
# entry (0x24a710, the player in a0, every frame, also while dead) the game's own calls run one after another -
# SetDead(0), SetDeadStart(0), CPlayerAnimation::RequestAnimationUseList(87) - then Main goes on. a0 / a1 / ra are put
# back after (at the entry they are the caller's: Main must return where it was called from).
REVIVE = ('    { extern uint32_t ps2xCoopReviveStep(uint8_t *, uint32_t, uint32_t *, uint32_t *);' + chr(10) +
          '      const uint32_t rvSelf = GPR_U32(ctx, 4), rvA1 = GPR_U32(ctx, 5), rvRa = GPR_U32(ctx, 31);' + chr(10) +
          '      for (int rvI = 0; rvI < 4; ++rvI) { uint32_t rvA0 = 0, rvB1 = 0;' + chr(10) +
          '        const uint32_t rvFn = ps2xCoopReviveStep(rdram, rvSelf, &rvA0, &rvB1);' + chr(10) +
          '        if (!rvFn) break;' + chr(10) +
          '        SET_GPR_U32(ctx, 4, rvA0); SET_GPR_U32(ctx, 5, rvB1); SET_GPR_U32(ctx, 31, 0x24A710u); ctx->pc = rvFn;' + chr(10) +
          '        if (!runtime->dispatchGuestBranch(rdram, ctx, rvFn, 0x24A710u, 0x24A710u, PS2Runtime::GuestBranchKind::DirectCall, "JAL")) return; }' + chr(10) +
          '      SET_GPR_U32(ctx, 4, rvSelf); SET_GPR_U32(ctx, 5, rvA1); SET_GPR_U32(ctx, 31, rvRa); ctx->pc = 0x24A710u; } // LOCAL PATCH (co-op revive)' + chr(10))
n = fair_hook('Main__7CPlayerFv_0x24a710.cpp', 0x24A710, REVIVE, 'LOCAL PATCH (co-op revive)')
print('co-op revive hook added:', n, '(0 = already done; 1 on a fresh runner)')
