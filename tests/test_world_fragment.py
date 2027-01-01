"""Contract checks for translation of the original world fragment programs."""
from pathlib import Path
import hashlib
import json
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
from compile_world_fragment import (ASSETS, VARIANTS, METAL_PRECISION_FIXTURES, compile_source,
                                    compile_fixed, compile_template, select_template,
                                    fragment_asset, metal_precision_fixture_header)


class WorldFragmentTests(unittest.TestCase):
    def test_metal_precise_masks_preserve_alias_lanes_sat_kill_and_instruction_count(self):
        source = ('OUTPUT o = result.color; PARAM a = program.env[0]; PARAM b = program.env[1]; '
                  'PARAM c = program.env[2]; TEMP t; MOV t, a; MAD t.xyz, t, b, c; '
                  'MAD_SAT o.xyzw, -t, b, -c; KIL t.w; MOV o.w, a.x; END;')
        legacy, metadata = compile_source(source)
        self.assertEqual(compile_source(source, metal_precise_masks=False), (legacy, metadata))
        code, actual = compile_source(source, metal_precise_masks=True)
        self.assertEqual(actual, metadata)
        self.assertEqual(actual['instruction_count'], 5)
        self.assertNotIn('_dark_metal_mask_', legacy)
        self.assertIn('precise float4 _dark_metal_mask_0 = 0;', code)
        compute = '_dark_metal_mask_0 = ((t) * (b) + (c));'
        copy = 't.xyz = (_dark_metal_mask_0).xyz;'
        self.assertIn(compute + '\n' + copy, code)
        self.assertIn('_dark_metal_mask_1 = ((-t) * (b) + (-c));\n'
                      'o.xyzw = (saturate(_dark_metal_mask_1)).xyzw;', code)
        self.assertIn('clip((t.wwww));', code)
        self.assertIn('_dark_metal_mask_2 = ((a.xxxx));\no.w = (_dark_metal_mask_2).w;', code)
        # Every masked store copies exactly its original destination lanes.
        self.assertEqual(re.findall(r'^(?:t|o)\.(\w+) =', code, re.M), ['xyz', 'xyzw', 'w'])
        self.assertLess(code.index('t = ((a));'), code.index(compute))
        self.assertLess(code.index(copy), code.index('_dark_metal_mask_1 = ((-t)'))
        unmasked = 'OUTPUT o = result.color; PARAM a = program.env[0]; MAD o, a, a, a; END;'
        self.assertEqual(compile_source(unmasked, metal_precise_masks=True), compile_source(unmasked))

    def test_metal_precise_mask_names_do_not_capture_original_identifiers(self):
        source = ('OUTPUT o = result.color; PARAM a = program.env[0]; TEMP _dark_metal_mask_0; '
                  'MOV _dark_metal_mask_0, a; MAD o.x, _dark_metal_mask_0, a, a; END;')
        code, metadata = compile_source(source, metal_precise_masks=True)
        self.assertEqual(code.count('precise float4 _dark_metal_mask_0 = 0;'), 1)
        self.assertIn('precise float4 _dark_metal_mask_1 = 0;', code)
        self.assertIn('_dark_metal_mask_1 = ((_dark_metal_mask_0) * (a) + (a));', code)
        self.assertEqual(metadata['instruction_count'], 2)

    def test_metal_precise_masks_are_independent_of_rsq_and_preserve_fixed_programs(self):
        source = ('OUTPUT o = result.color; PARAM a = program.env[0]; TEMP t; '
                  'RSQ t.x, a.w; MAD o.xyz, t, a, a; END;')
        masks, metadata = compile_source(source, metal_precise_masks=True)
        both, actual = compile_source(source, metal_precise_masks=True, metal_native_ops=True)
        self.assertEqual(actual, metadata)
        self.assertIn('_dark_metal_mask_0 = (((float4)(1.0 / sqrt(abs((a.wwww).x)))));', masks)
        self.assertIn('_dark_metal_mask_0 = (((float4)(DARK_ARB_RSQ_SCALAR((a.wwww).x))));', both)
        self.assertEqual(masks.count('precise float4 _dark_metal_mask_'), 2)
        self.assertEqual(both.count('precise float4 _dark_metal_mask_'), 2)
        fixed = 'ps_2_0\ndcl v0\nmov r0, v0\nmov oC0.rgb, r0\nmov oC0.a, r0.x\n'
        legacy, expected = compile_fixed(fixed)
        code, actual = compile_fixed(fixed, metal_precise_masks=True)
        self.assertEqual(actual, expected)
        self.assertEqual(actual['instruction_count'], 3)
        self.assertNotIn('_dark_metal_mask_', legacy)
        self.assertIn('outColor.xyz = (_dark_metal_mask_0).xyz;', code)
        self.assertIn('outColor.w = (_dark_metal_mask_1).w;', code)

    def test_metal_precise_mask_gpu_fixtures_are_generated_from_real_lowering(self):
        prefix = ('OUTPUT o = result.color; PARAM a = program.env[0]; '
                  'PARAM b = program.env[1]; PARAM c = program.env[2]; '
                  'PARAM keep = program.env[3]; TEMP t; ')
        header = metal_precision_fixture_header()
        self.assertEqual(len(METAL_PRECISION_FIXTURES), 6)
        for name, instructions, mask, alias in METAL_PRECISION_FIXTURES:
            code, metadata = compile_source(prefix + instructions + ' END;', metal_precise_masks=True)
            self.assertEqual(len(re.findall(r'\bMAD(?:_SAT)?\b', instructions)), 1)
            self.assertIn(f'{{"{name}", R"DARKMASK({code})DARKMASK", {mask}, {str(alias).lower()}}}', header)
            self.assertEqual(metadata, compile_source(prefix + instructions + ' END;')[1])

    def test_metal_precise_masks_cli_preserves_original_manifest_and_default_output(self):
        with tempfile.TemporaryDirectory() as directory:
            default, metal = Path(directory) / 'default', Path(directory) / 'metal'
            for output, extra in ((default, []), (metal, ['--metal-precise-masks'])):
                result = subprocess.run([sys.executable, str(ROOT / 'tools/compile_world_fragment.py'),
                    '--game-dir', str(ROOT / 'Darkness'), '--output-dir', str(output), *extra], capture_output=True)
                self.assertEqual(result.returncode, 0, result.stderr.decode())
            for name in ('engine_world_fragments.source.json', 'engine_world_fragment_bindings.generated.h'):
                self.assertEqual((default / name).read_bytes(), (metal / name).read_bytes())
            self.assertNotIn('MetalPrecisionFixtures', (default / 'engine_world_fragments.generated.h').read_text())
            self.assertIn(metal_precision_fixture_header(), (metal / 'engine_world_fragments.generated.h').read_text())
            fixed = (metal / 'MRenderXenon_Attrib_TexEnvMode01.native.hlsl').read_text()
            lighting = (metal / 'XRShader_FP20_LF.native.hlsl').read_text()
            self.assertIn('precise float4 _dark_metal_mask_', fixed)
            self.assertIn('precise float4 _dark_metal_mask_', lighting)
            self.assertNotIn('DARK_ARB_RSQ_SCALAR', lighting)  # Independent from RSQ tagging.

    def test_metal_rsq_tags_preserve_legacy_default_and_other_opcodes(self):
        source = ('OUTPUT o = result.color; PARAM c = program.env[0]; TEMP t; '
                  'RSQ t.xz, -c.w; RCP t.y, c.x; RSQ_SAT o.yw, t.x; MOV o.xz, t; END;')
        legacy, metadata = compile_source(source)
        # Pinned before adding the opt-in flag: the Windows/default path must
        # retain every byte, including masked lanes and precise declarations.
        self.assertEqual(hashlib.sha256(legacy.encode()).hexdigest(),
                         'a7ce19e28e9f78f873440c23f780344e5a21ddea3b14691052d12320398a0232')
        self.assertEqual(compile_source(source, metal_native_ops=False), (legacy, metadata))
        tagged, tagged_metadata = compile_source(source, metal_native_ops=True)
        self.assertEqual(tagged_metadata, metadata)
        self.assertTrue(tagged.startswith('#ifndef DARK_ARB_RSQ_SCALAR\n'
                                         '#define DARK_ARB_RSQ_SCALAR(x) (1.0 / sqrt(abs(x)))\n'
                                         '#endif\n'))
        self.assertIn('t.xz = (((float4)(DARK_ARB_RSQ_SCALAR((-c.wwww).x)))).xz;', tagged)
        self.assertIn('o.yw = (saturate(((float4)(DARK_ARB_RSQ_SCALAR((t.xxxx).x))))).yw;', tagged)
        self.assertIn('t.y = (((float4)(1.0 / (c.xxxx).x))).y;', tagged)
        self.assertNotIn('rsqrt(', tagged)  # Intrinsic selection belongs only to the Metal caller.
        no_rsq = 'OUTPUT o = result.color; PARAM c = program.env[0]; RCP o, c.x; END;'
        self.assertEqual(compile_source(no_rsq, metal_native_ops=True), compile_source(no_rsq))

    def test_metal_native_ops_cli_preserves_bindings_and_untagged_programs(self):
        with tempfile.TemporaryDirectory() as directory:
            default = Path(directory) / 'default'
            metal = Path(directory) / 'metal'
            for output, extra in ((default, []), (metal, ['--metal-native-ops'])):
                result = subprocess.run([sys.executable, str(ROOT / 'tools/compile_world_fragment.py'),
                                         '--game-dir', str(ROOT / 'Darkness'), '--output-dir', str(output), *extra],
                                        capture_output=True)
                self.assertEqual(result.returncode, 0, result.stderr.decode())
            for filename in ('engine_world_fragments.source.json', 'engine_world_fragment_bindings.generated.h'):
                self.assertEqual((default / filename).read_bytes(), (metal / filename).read_bytes())
            manifest = json.loads((default / 'engine_world_fragments.source.json').read_text())
            self.assertIn('XRShader_FP20_LF', manifest['programs'])
            tagged_count = 0
            for legacy_path in default.glob('*.native.hlsl'):
                legacy = legacy_path.read_text()
                tagged = (metal / legacy_path.name).read_text()
                self.assertNotIn('DARK_ARB_RSQ_SCALAR', legacy)
                if '1.0 / sqrt(abs(' in legacy:
                    tagged_count += 1
                    self.assertIn('DARK_ARB_RSQ_SCALAR', tagged)
                    self.assertEqual(tagged.count('DARK_ARB_RSQ_SCALAR(') - 1,
                                     legacy.count('1.0 / sqrt(abs('))
                else:
                    self.assertEqual(tagged, legacy)
            self.assertGreater(tagged_count, 10)

    def test_transparent_mesh_restores_saved_rgb_with_opacity_alpha(self):
        name = 'XREngine_TransparentMesh'
        source = (ROOT / 'Darkness/System/Gl/ARB_fragment_program' / (name + '.fp')).read_text(encoding='latin-1')
        self.assertEqual(VARIANTS[name], [0])
        code, metadata = compile_source(select_template(source, 0))
        self.assertEqual(metadata['textures'], {0: '2D'})
        self.assertEqual(metadata['instruction_count'], 3)
        self.assertIn('t0 = ((texture0.Sample(sampler0, (tc0).xy) * sampleScale[0]));', code)
        self.assertIn('t0.w = ((p0.xxxx)).w;', code)
        self.assertIn('oCol = ((t0));', code)
        self.assertNotIn('texture1', code)
        with self.assertRaises(ValueError):
            select_template(source, 1)

    def test_water_variants_keep_reflection_refraction_and_fog(self):
        directory = ROOT / 'Darkness/System/Gl/ARB_fragment_program'
        includes = {'Include_XREngine_Fog.fph': (directory / 'Include_XREngine_Fog.fph').read_text(encoding='latin-1')}
        for name in ('VBOp_FP20_Water', 'VBOp_FP20_CubeWater', 'VBOp_FP20_Water2', 'VBOp_FP20_CubeWater2'):
            source = (directory / (name + '.fp')).read_text(encoding='latin-1')
            for flags in VARIANTS[name]:
                code, metadata = compile_source(select_template(source, flags, includes))
                slots = {0: 'CUBE' if 'Cube' in name else '2D', 1: '2D', 2: '2D', 4: '2D'}
                if flags & 2: slots[7] = 'CUBE'
                if flags & 4: slots[6] = '2D'
                self.assertEqual(metadata['textures'], slots)
                self.assertIn('texture4.Sample(', code)
                self.assertNotIn('@', code)

    def test_decals_preserve_projection_kills_lights_and_high_constants(self):
        directory = ROOT / 'Darkness/System/Gl/ARB_fragment_program'
        source = (directory / 'XRShader_FP20_Decal.fp').read_text(encoding='latin-1')
        self.assertEqual(len(VARIANTS['XRShader_FP20_Decal']), 20)
        for flags in VARIANTS['XRShader_FP20_Decal']:
            code, metadata = compile_source(select_template(source, flags))
            slots = {0: '2D', 1: '2D', 2: '2D'}
            for bit, slot in ((16, 3), (32, 4), (64, 5)):
                if flags & bit: slots[slot] = 'CUBE'
            self.assertEqual(metadata['textures'], slots)
            self.assertEqual('clip(' in code, bool(flags & 1))
            if flags == 127:
                self.assertIn('env[33]', code)
                self.assertIn('abs((r2.xxxx))', code)
        code, metadata = compile_source((directory / 'XRShader_DecalTMProj.fp').read_text(encoding='latin-1'))
        self.assertEqual(metadata['textures'], {0: '2D'})
        self.assertEqual(code.count('clip('), 3)
        for v in ('r2', 'r0', 'r1'):
            self.assertIn(f'clip(min(min(({v}).x, ({v}).y), min(({v}).z, ({v}).w)));', code)
        code, _ = compile_source('OUTPUT o = result.color; PARAM c = program.env[0]; ABS_SAT o.xz, -c; MOV o.yw, 1; END')
        self.assertIn('o.xz = (saturate(abs((-c)))).xz;', code)
        with self.assertRaises(ValueError):
            compile_source('OUTPUT o = result.color; ABS o, 1, 2; END')

    def test_world_video_keeps_both_planes_chroma_channels_and_alpha(self):
        name = 'CMWnd_ModTexture_PaintVideo_YUV2RGB'
        source = (ROOT / 'Darkness/System/Gl/ARB_fragment_program' / (name + '.fp')).read_text(encoding='latin-1')
        self.assertEqual(VARIANTS[name], [0])
        code, metadata = compile_source(source)
        self.assertEqual(metadata['textures'], {0: '2D', 1: '2D'})
        self.assertEqual(metadata['instruction_count'], 11)
        # The owned A8L8 view supplies U in RGB and V in alpha. Preserve
        # their separate blue/red coefficients, authored tint and zero alpha.
        self.assertIn('RGB.xy = ((VScale.xyzw) * (YUV.wwww) + (RGB)).xy;', code)
        self.assertIn('RGB.yz = ((UScale.xyzw) * (YUV.yyyy) + (RGB)).yz;', code)
        self.assertIn('RESULT.xyz = (saturate((RGB) * (iCol))).xyz;', code)
        self.assertIn('RESULT.w = ((UScale.xxxx)).w;', code)

    def test_darkness_vision_permutations_and_xenon_depth(self):
        directory = ROOT / 'Darkness/System/Gl/ARB_fragment_program'
        for stage in (0, 1):
            name = f'WClientMod_DV5_{stage}'
            self.assertEqual(VARIANTS[name], [0, 1, 2])
            for flags in (0, 1, 2):
                code, meta = compile_source(select_template((directory / f'{name}.fp').read_text(encoding='latin-1'), flags))
                slots = {0, 1, 2, 4} if stage == 0 else {0}
                if flags:
                    slots.add(5 if stage == 0 else 1)
                self.assertEqual(meta['textures'], {slot: '2D' for slot in slots})
                self.assertNotIn('@', code)
                if stage == 0:
                    self.assertTrue(meta['conditions']['xenon'])
                    self.assertIn('clip((r0.xxxx));', code)
                    self.assertIn('tdepth.w = (((float4)(1.0)) - (tdepth.xxxx)).w;', code)
                    self.assertNotIn('floor(', code) # Console depth is native float, not RGB packed.
                    self.assertNotIn('PixelPosV.z = ((PixelPosV) * ((float4)(0.5))).z;', code)
                    self.assertEqual(code.count('texture1.Sample('), 9)

    def test_vector_kill_checks_every_lane_after_swizzling(self):
        code, meta = compile_source('OUTPUT o = result.color; PARAM c = program.env[0]; '
                                    'KIL c; KIL -c.baba; KIL c.wwww; MOV o, 1; END')
        self.assertEqual(meta['instruction_count'], 4)
        self.assertIn('clip((c.wwww));', code)
        self.assertIn('clip(min(min((c).x, (c).y), min((c).z, (c).w)));', code)
        self.assertIn('clip(min(min((-c.zwzw).x, (-c.zwzw).y), min((-c.zwzw).z, (-c.zwzw).w)));', code)

    def test_kill_operand_and_nested_platform_conditions(self):
        code, _ = compile_source('''OUTPUT o = result.color;
@if xenon
@if platform_pc
MOV o, 2;
@else
MOV o, 1;
@endif
@else
MOV o, 3;
@endif
END''')
        self.assertIn('o = (((float4)(1)));', code)
        self.assertNotIn('((float4)(2))', code)
        self.assertNotIn('((float4)(3))', code)
        with self.assertRaises(ValueError):
            compile_source('OUTPUT o = result.color; KIL missing; END')

    def test_other_world_grain_preserves_xenon_depth_world_noise_and_distance_fade(self):
        source = (ROOT / 'Darkness/System/Gl/ARB_fragment_program/WClientMod_OW1_1.fp').read_text(encoding='latin-1')
        self.assertEqual(VARIANTS['WClientMod_OW1_1'], [0])
        code, metadata = compile_source(select_template(source, 0))
        self.assertEqual(metadata['textures'], {0: '2D', 1: '2D', 2: '2D'})
        self.assertEqual(metadata['instruction_count'], 62)
        self.assertTrue(metadata['conditions']['xenon'])
        # The console uses a float reversed-depth resolve. Packed RGB depth
        # and the PC-only reconstruction branch would put the grain elsewhere.
        self.assertIn('tdepth.w = (((float4)(1.0)) - (tdepth.xxxx)).w;', code)
        self.assertNotIn('floor(', code)
        self.assertIn('PixelPosV.z = ((r2.yyyy) * (-VPConst.zzzz)).z;', code)
        for row in range(3):
            self.assertIn(f'V2WRow{row} = env[{row + 5}]', code)
            self.assertIn(f'dot((PixelPosV).xyzw, (V2WRow{row}).xyzw)', code)
        self.assertEqual(code.count('texture1.Sample('), 4)
        self.assertEqual(code.count('texture0.Sample('), 5)
        self.assertIn('r1.yw = ((TimeLevels.xxxx) * ((float4)(1)) + (r1)).yw;', code)
        self.assertIn('r1 = ((r1) * (TimeLevels.wwww));', code)
        self.assertEqual(code.count('r1 = ((r1) * (r1));'), 3)
        # The original fades grain from view distance 16 to 26 while keeping
        # alpha opaque; it does not fade the whole resulting color vector.
        self.assertIn('r1.w = ((PixelPosV.zzzz) - ((float4)(16))).w;', code)
        self.assertIn('r1.w = (saturate((r1.wwww) * ((float4)(0.1)))).w;', code)
        self.assertIn('r0.xyz = ((r0) * (r1.wwww)).xyz;', code)
        self.assertIn('r0.w = (((float4)(1))).w;', code)
        self.assertNotIn('@', code)

    def test_other_world_composite_subtracts_grain_with_only_lower_clamp(self):
        source = (ROOT / 'Darkness/System/Gl/ARB_fragment_program/WClientMod_OW1_2.fp').read_text(encoding='latin-1')
        self.assertEqual(VARIANTS['WClientMod_OW1_2'], [0])
        code, metadata = compile_source(select_template(source, 0))
        self.assertEqual(metadata['textures'], {0: '2D', 1: '2D'})
        self.assertEqual(metadata['instruction_count'], 5)
        self.assertIn('texture0.Sample(sampler0, (tc0).xy)', code)
        self.assertIn('texture1.Sample(sampler1, (tc1).xy)', code)
        self.assertIn('r0 = ((t0) - (t1));', code)
        self.assertIn('r0 = (max((r0), ((float4)(0))));', code)
        self.assertIn('oCol = ((r0));', code)
        self.assertNotIn('saturate(', code) # Preserve scene values above one.

    def test_final_composite_without_motion_blur_and_optional_bloom(self):
        source = (ROOT / 'Darkness/System/Gl/ARB_fragment_program/XREngine_Final5.fp').read_text(encoding='latin-1')
        for flags in range(0, 16, 2):
            self.assertIn(flags, VARIANTS['XREngine_Final5'])
            code, metadata = compile_source(select_template(source, flags))
            self.assertNotIn(3, metadata['textures'])
            self.assertNotIn(4, metadata['textures'])
            self.assertEqual(code.count('texture0.Sample('), 1)
            self.assertEqual(1 in metadata['textures'], bool(flags & 8))
            self.assertEqual(2 in metadata['textures'], bool(flags & 4))

    def test_color_lookup_coordinates_change_only_the_two_named_consumers(self):
        directory = ROOT / 'Darkness/System/Gl/ARB_fragment_program'
        consumers = [('XREngine_CCFuser', 2, 1)] + [
            ('XREngine_Final5', flags, 2) for flags in range(16) if flags & 4]
        for name, flags, slot in consumers:
            with self.subTest(name=name, flags=flags):
                source = (directory / (name + '.fp')).read_text(encoding='latin-1')
                original, original_metadata = compile_source(select_template(source, flags))
                code, metadata = compile_template(source, name, flags)
                self.assertEqual(metadata, original_metadata)
                self.assertIn('cbuffer NativeColorLookup : register(b3)', code)
                self.assertIn('float inverseLookupScale;\n    uint logicalLookupMask;\n    uint2 lookupPadding;', code)
                self.assertIn('if ((logicalLookupMask & (1u << slot)) == 0) return uv;', code)
                self.assertIn('float2 logicalSize = float2(324.0, 18.0);', code)
                self.assertIn('float2 p = uv * logicalSize - 0.5;', code)
                self.assertIn('float2 i = floor(p);\n    float2 f = frac(p);', code)
                self.assertIn('return (i + 1.0 + (f - 0.5) * inverseLookupScale) / logicalSize;', code)
                self.assertEqual(code.count(f'texture{slot}.Sample('), 2)
                corrected = f'nativeColorLookupUv((r2).xy, {slot})'
                self.assertEqual(code.count(corrected), 2)
                self.assertIn(f'texture{slot}.Sample(sampler{slot}, {corrected}) * sampleScale[{slot}]', code)
                # Strip only the host helper and its two coordinate wrappers.
                # Every original sample, address mode, exponent multiply,
                # masked instruction and blue-slice interpolation must survive.
                begin = code.index('cbuffer NativeColorLookup')
                end = code.index('struct Fragment', begin)
                restored = (code[:begin] + code[end:]).replace(corrected, '(r2).xy')
                self.assertEqual(restored, original)

    def test_non_lookup_generated_sources_remain_byte_identical(self):
        directory = ROOT / 'Darkness/System/Gl/ARB_fragment_program'
        includes = {Path(name).name: (ROOT / 'Darkness' / name).read_text(encoding='latin-1')
                    for name in ASSETS if name.endswith('.fph')}
        for name, variants in VARIANTS.items():
            path = fragment_asset(ROOT / 'Darkness', f'System/Gl/ARB_fragment_program/{name}.fp')
            source = path.read_text(encoding='latin-1')
            for flags in variants:
                if (name == 'XREngine_CCFuser' and flags == 2 or
                        name == 'XREngine_Final5' and flags & 4 or
                        name == 'GUIFadeToWhite' and flags == 0):
                    continue
                with self.subTest(name=name, flags=flags):
                    self.assertEqual(compile_template(source, name, flags, includes),
                                     compile_source(select_template(source, flags, includes)))
        # An identical instruction stream under another name cannot opt in.
        for name, flags in (('XREngine_CCFuser', 2), ('XREngine_Final5', 4)):
            source = (directory / (name + '.fp')).read_text(encoding='latin-1')
            self.assertEqual(compile_template(source, name + '_other', flags),
                             compile_source(select_template(source, flags)))

    def test_gui_fade_keeps_source_rgb_with_original_neutral_fade_and_alpha(self):
        path = ROOT / 'Darkness/System/Gl/ARB_fragment_program/GUIFadeToWhite.fp'
        source = path.read_text(encoding='latin-1')
        original, original_metadata = compile_source(source)
        code, metadata = compile_template(source, 'GUIFadeToWhite', 0)
        fade = 'oCol.xyz = ((c0.xxxx) * (p1.zzzz) + (t0) * (1 - (p1.zzzz))).xyz;\n'
        self.assertEqual(code.count(fade), 1)
        # Strip the RGB override to recover the original shader byte for byte:
        # samples, timers and alpha survive; RGB keeps the original neutral fade
        # over the unboosted source instead of the colored four-tap boost.
        self.assertEqual(code.replace(fade, ''), original)
        self.assertEqual(metadata['instruction_count'], original_metadata['instruction_count'] + 1)
        self.assertEqual(metadata['native_adjustment'], 'source_rgb_with_original_gui_fade')
        self.assertEqual(metadata['textures'], original_metadata['textures'])
        self.assertEqual(compile_template(source, 'GUIFadeToWhite_other', 0),
                         (original, original_metadata))
        # main() decodes raw asset bytes, preserving CRLF; read_text normalizes
        # newlines. Both explicit styles and the raw asset must opt in identically.
        for label, variant in (('LF', source), ('CRLF', source.replace('\n', '\r\n')),
                               ('raw asset', path.read_bytes().decode('latin-1'))):
            with self.subTest(newlines=label):
                self.assertEqual(compile_template(variant, 'GUIFadeToWhite', 0), (code, metadata))
                self.assertEqual(compile_source(variant), (original, original_metadata))
        boost = 'MAD r0, r0, p1.y, t0;'
        fade = 'LRP oCol, p1.z, c0.xxxx, r0;'
        for newline in ('\n', '\r\n'):
            variant = source.replace('\n', newline)
            for malformed in (variant.replace(boost, ''), variant.replace(boost, boost + boost),
                              variant.replace(fade, ''), variant.replace(fade, fade + fade),
                              variant.replace(boost + newline + fade, fade + newline + boost)):
                with self.assertRaisesRegex(ValueError, 'GUI fade output'):
                    compile_template(malformed, 'GUIFadeToWhite', 0)

    def test_shadow_projector_keeps_scaled_filter_bounds_unsigned(self):
        source = (ROOT / 'Darkness/System/Gl/ARB_fragment_program/XREngine_ShadowProj.fp').read_text(encoding='latin-1')
        code, _ = compile_source(select_template(source, 8))
        self.assertIn('uint width = 3u * shadowScale;', code)
        for axis in ('nx', 'ny'):
            self.assertIn(f'for (uint {axis} = 0u; {axis} <= width; ++{axis})', code)
        self.assertIn('nativeTotal / (width * width)', code)

    def test_shadow_projector_retains_logical_filter_for_unscaled_and_cpu_atlases(self):
        source = (ROOT / 'Darkness/System/Gl/ARB_fragment_program/XREngine_ShadowProj.fp').read_text(encoding='latin-1')
        code, metadata = compile_source(select_template(source, 8))
        self.assertEqual(VARIANTS['XREngine_ShadowProj'], [8])
        self.assertEqual(metadata['textures'], {0: '2D', 1: '2D'})
        self.assertIn('position.xy / env[9].xy - 0.5', code)
        self.assertIn('(base + float2(x - 1, y - 1) + 0.5) * env[9].xy', code)
        self.assertIn('float4(1 - fraction.x, 1, 1, fraction.x)', code)
        self.assertIn('float4(1 - fraction.y, 1, 1, fraction.y)', code)
        self.assertIn('* weightX[x] * weightY[y]', code)
        self.assertIn('coverage = saturate(total * (1.0 / 9.0))', code)
        self.assertIn('texture0.SampleLevel(sampler0, uv, 0)', code)
        # Original ShadowMapStep is step(receiver, sampledDepth). Its result
        # is shadow coverage: cleared reversed depth (zero) must remain lit.
        self.assertIn('depth >= position.z', code)
        self.assertNotIn('@', code)

    def test_original_programs_and_texture_dimensions(self):
        for name, expected in ASSETS.items():
            self.assertEqual(hashlib.sha256(fragment_asset(ROOT / 'Darkness', name).read_bytes()).hexdigest(), expected)
        directory = ROOT / 'Darkness/System/Gl/ARB_fragment_program'
        for name, count, textures in [('XRShader_FP20_NDSP', 37, {0: '2D', 1: '2D', 2: '2D', 4: 'CUBE'}),
                                      ('XRShader_FP20_NDS', 35, {0: '2D', 1: '2D', 2: '2D'}),
                                      ('XRShader_MotionMap', 9, {}),
                                      ('XREngine_MulFilter', 10, {})]:
            source = (directory / (name + '.fp')).read_text(encoding='latin-1')
            code, metadata = compile_source(source)
            self.assertEqual((code, metadata), compile_source(source))
            self.assertEqual(metadata['instruction_count'], count)
            self.assertEqual(metadata['textures'], textures)
            self.assertNotIn('@', code)

    def test_original_projected_texture_divides_by_q_and_keeps_color(self):
        source = (ROOT / 'Darkness/System/Gl/ARB_fragment_program/TexEnvProj1.fp').read_text(encoding='latin-1')
        code, metadata = compile_source(select_template(source, 0))
        self.assertEqual(VARIANTS['TexEnvProj1'], [0])
        self.assertEqual(metadata['textures'], {0: '2D'})
        self.assertEqual(metadata['instruction_count'], 2)
        self.assertIn('texture0.Sample(sampler0, ((tc0).xy / (tc0).w)) * sampleScale[0]', code)
        self.assertIn('oCol = ((tex0) * (v0));', code)
        self.assertNotIn('max(', code)  # Negative Q is not clamped by TXP.
        # Projection follows source swizzling; masked writes retain all other
        # destination lanes, just as they do for ordinary texture fetches.
        code, metadata = compile_source('OUTPUT o = result.color; ATTRIB tc = fragment.texcoord[0]; '
                                        'TXP o.rg, tc.wzyx, texture[3], 2D; END')
        self.assertEqual(metadata['textures'], {3: '2D'})
        self.assertIn('texture3.Sample(sampler3, ((tc.wzyx).xy / (tc.wzyx).w))', code)
        self.assertRegex(code, r'o\.xy = .*\.xy;')

    def test_sparse_constants_and_masked_output(self):
        code, _ = compile_source('OUTPUT o = result.color; PARAM a = program.env[19]; '
                                 'PARAM b = program.env[2]; MOV o.rgb, a; MOV o.a, b.x; END')
        self.assertIn('a = env[19]', code)
        self.assertIn('b = env[2]', code)
        # Updating alpha must retain the RGB value from the preceding instruction.
        self.assertRegex(code, r'o\.xyz = .*\.xyz;')
        self.assertRegex(code, r'o\.w = .*\.w;')
        self.assertNotIn('env[0]', code)

    def test_darkness_voice_effect_keeps_all_masks(self):
        source = (ROOT / 'Darkness/System/Gl/ARB_fragment_program/XREngine_RadialBlurInvert.fp').read_text(encoding='latin-1')
        code, metadata = compile_source(source)
        self.assertEqual(metadata['instruction_count'], 49)
        self.assertEqual(metadata['textures'], {0: '2D', 1: '2D', 2: '2D', 3: '2D'})
        self.assertEqual(code.count('texture0.Sample('), 8)
        for slot in (1, 2, 3):
            self.assertEqual(code.count(f'texture{slot}.Sample('), 1)
        self.assertIn('p7 = env[7]', code)

    def test_lrp_weights_first_operand(self):
        code, _ = compile_source('OUTPUT o = result.color; PARAM a = program.env[0]; '
                                 'PARAM b = program.env[1]; PARAM c = program.env[2]; LRP o, a, b, c; END')
        expression = re.search(r'^o = (.+);$', code, re.M)[1]
        # Evaluate the emitted arithmetic against independently chosen endpoints
        # and an interior point. A reversed interpolation used to pass compilation.
        for a, expected in [(0, .3), (1, .8), (.2, .4)]:
            self.assertAlmostEqual(eval(expression, {'__builtins__': {}}, {'a': a, 'b': .8, 'c': .3}), expected)

    def test_original_hurt_blur_samples_constants_and_cone(self):
        source = (ROOT / 'Darkness/System/Gl/ARB_fragment_program/XREngine_RadialBlurHurt.fp').read_text(encoding='latin-1')
        self.assertEqual(VARIANTS['XREngine_RadialBlurHurt'], [0])
        code, metadata = compile_source(select_template(source, 0))
        self.assertEqual(metadata['textures'], {0: '2D'})
        self.assertEqual(metadata['instruction_count'], 60)
        self.assertEqual(code.count('texture0.Sample('), 8)
        for register in range(9):
            self.assertIn(f'p{register} = env[{register}]', code)
        # Keep the original two normalizations, including their zero-radius
        # arithmetic, and square only RGB before the eight-sample average.
        self.assertEqual(code.count('1.0 / sqrt(abs('), 2)
        self.assertIn('rScale.w = ((r0.zzzz) * (r0.wwww)).w;', code)
        for sample in range(8):
            self.assertIn(f'r{sample}.xyz = ((r{sample}) * (r{sample})).xyz;', code)

        def assignment(dest, occurrence, values):
            expressions = re.findall(r'^' + re.escape(dest) + r' = \((.*)\)(?:\.[xyzw]+)?;$', code, re.M)
            expression = expressions[occurrence]
            for key, value in values.items():
                expression = expression.replace(key, repr(value))
            return eval(expression, {'__builtins__': {}}, {'min': min, 'max': max})

        # Independent clamp/cone endpoints and interior values distinguish this
        # original effect from RadialBlur and the four-texture Invert effect.
        for radius in (.125, .5, 1.0, 2.0):
            raw = assignment('rScale.x', 0, {'p8.yyyy': 1.5, 'p8.xxxx': -.25, 'rScale.wwww': radius})
            zone = assignment('rScale.x', 1, {'rScale.xxxx': raw, 'c0.yyyy': 1})
            zone = assignment('rScale.x', 2, {'rScale.xxxx': zone, 'c0.zzzz': 0})
            expected_zone = max(0, min(1, -.25 + 1.75 * radius))
            self.assertAlmostEqual(zone, expected_zone)
            for direction in (-1.0, .2, .6, 1.0):
                cone = direction
                for index, values in enumerate(({'p7.yyyy': .25}, {'p7.zzzz': 2},
                                                {'c0.zzzz': 0}, {'c0.yyyy': 1},
                                                {'rScale.xxxx': zone}, {'c0.yyyy': 1},
                                                {'p7.wwww': .7}), start=3):
                    cone = assignment('rDir.w', index, {'rDir.wwww': cone, **values})
                self.assertAlmostEqual(cone, .7 * expected_zone * max(0, min(1, (direction - .25) * 2)))
        self.assertIn('oCol = ((r0) * (p5) + (rDir.wzzz));', code)

    def test_original_mul_filter_fade_and_bindings(self):
        name = 'System/Gl/ARB_fragment_program/XREngine_MulFilter.fp'
        source = (ROOT / 'Darkness' / name).read_text(encoding='latin-1')
        self.assertEqual(VARIANTS['XREngine_MulFilter'], [0])
        code, metadata = compile_source(select_template(source, 0))
        self.assertEqual(metadata['textures'], {})
        self.assertEqual(metadata['instruction_count'], 10)
        self.assertIn('tc0 = input.tex[0]', code)
        self.assertIn('p0 = env[0]', code)
        self.assertIn('p1 = env[1]', code)
        # Preserve the original RSQ -> multiply sequence, including its zero
        # radius behavior. Do not replace it with a guessed epsilon or sqrt.
        self.assertIn('r0.z = (((float4)(1.0 / sqrt(abs((r0.wwww).x))))).z;', code)
        self.assertIn('rScale.w = ((r0.zzzz) * (r0.wwww)).w;', code)
        self.assertNotIn('saturate(', code)

        def assignment(dest, occurrence, values):
            expressions = re.findall(r'^' + re.escape(dest) + r' = \((.*)\)(?:\.[xyzw]+)?;$', code, re.M)
            expression = expressions[occurrence]
            for key, value in values.items():
                expression = expression.replace(key, repr(value))
            return eval(expression, {'__builtins__': {}}, {'min': min, 'max': max})

        # Evaluate the emitted interpolation arithmetic with asymmetric colors,
        # both clamp limits, and a partial fade. A reversed LRP produces a
        # different result even though the shader still compiles.
        for radius in (.125, .5, 1.0, 2.0):
            for low, high in ((0, 1), (-.5, 2), (.8, .2)):
                raw = assignment('rScale.x', 0, {'p0.yyyy': high, 'p0.xxxx': low, 'rScale.wwww': radius})
                upper = assignment('rScale.x', 1, {'rScale.xxxx': raw, 'c0.yyyy': 1})
                scale = assignment('rScale.x', 2, {'rScale.xxxx': upper, 'c0.zzzz': 0})
                expected_scale = max(0, min(1, low + radius * (high - low)))
                self.assertAlmostEqual(scale, expected_scale)
                for strength in (0, .25, 1):
                    for tint in (-.2, .4, 1.5, strength):
                        mixed = assignment('r0', 1, {'rScale.xxxx': scale, 'c0.yyyy': 1, 'p1': tint})
                        actual = assignment('oCol', 0, {'p1.wwww': strength, 'r0': mixed, 'c0.yyyy': 1})
                        self.assertAlmostEqual(actual, 1 + strength * ((1 - expected_scale) * (tint - 1)))

    def test_darkness_fixed_composite_keeps_both_texture_stages(self):
        source = (ROOT / 'Darkness/System/Xenon/FragmentProgram/MRenderXenon_Attrib_TexEnvMode02.fp').read_text(encoding='latin-1')
        code, metadata = compile_fixed(source)
        self.assertEqual(metadata['textures'], {0: '2D', 1: '2D'})
        self.assertEqual(metadata['instruction_count'], 12)
        for slot in (0, 1):
            self.assertEqual(code.count(f'texture{slot}.Sample('), 1)
            self.assertIn(f'input.tex[{slot}]', code)
        self.assertIn('c0 = env[0]', code)

    def test_inactive_branches_do_not_leak(self):
        code, _ = compile_source('OUTPUT o = result.color;\n@if dynmip\nBOGUS o, 0;\n'
                                 '@if support_normalize\nBOGUS o, 1;\n@else\nBOGUS o, 2;\n@endif\n'
                                 '@else\nMOV o, 1;\n@endif\nEND')
        self.assertNotIn('BOGUS', code)

    def test_duplicate_else_rejected_in_active_and_inactive_branches(self):
        duplicate = ('@if dynmip\nMOV o, 1;\n@else\nMOV o, 2;\n'
                     '@else\nMOV o, 3;\n@endif\n')
        for wrapper in ('{}', '@if platform_pc\n{}@endif\n',
                        '@if platform_pc\n@else\n{}@endif\n'):
            with self.subTest(wrapper=wrapper), self.assertRaisesRegex(ValueError, 'Duplicate else'):
                compile_source('OUTPUT o = result.color;\n' + wrapper.format(duplicate) + 'END')

    def test_nested_and_sibling_else_branches_remain_independent(self):
        code, metadata = compile_source(
            'OUTPUT o = result.color;\n'
            '@if dynmip\nBOGUS o, 0;\n@else\n'
            '@if support_normalize\nBOGUS o, 1;\n@else\nMOV o, 2;\n@endif\n'
            'ADD o, o, 3;\n@endif\n'
            '@if platform_pc\nBOGUS o, 4;\n@else\nMUL o, o, 5;\n@endif\nEND')
        self.assertNotIn('BOGUS', code)
        self.assertEqual(metadata['instruction_count'], 3)

    def test_original_anisotropic_cross_product_and_dimensions(self):
        source = (ROOT / 'Darkness/System/Gl/ARB_fragment_program/XRShader_FP20_NDSEATP.fp').read_text(encoding='latin-1')
        # All original combinations retain the cross product only with aniso.
        for flags in range(32):
            code, metadata = compile_source(select_template(source, flags))
            self.assertEqual('cross(' in code, bool(flags & 4))
            # The original source issues this fetch unconditionally; D3D's
            # compiled binding reflection removes it when its result is unused.
            self.assertEqual(metadata['textures'][8], '2D')
        # ARB XPD leaves W undefined; no native material may depend on it.
        for mask in ('', '.w', '.xyzw'):
            with self.assertRaisesRegex(ValueError, 'XPD W'):
                compile_source('OUTPUT o = result.color; TEMP t; XPD o' + mask + ', t, t; END')

    def test_unsupported_input_fails_closed(self):
        prefix = 'OUTPUT o = result.color; TEMP t; '
        for tail in ('BAD o, t;', 'ADD o, t;', 'MOV o, missing;', 'PARAM a = program.env[256];',
                     'TEX o, t, texture[16], 2D;', 'TEX o, t, texture[4], CUBE; TEX o, t, texture[4], 2D;',
                     'TXP o, t, texture[16], 2D;', 'TXP o, t, texture[0], CUBE;',
                     'TXP o, t, texture[0], PCF4X42D;', 'TXP o, t, texture[0];',
                     '\n@if unknown\nMOV o, t;\n@endif', '\n@else', '\n@if dynmip'):
            with self.subTest(tail=tail), self.assertRaises(ValueError):
                compile_source(prefix + tail)

    def test_genenv2_disc_spelling_preserves_shader_identity(self):
        name = 'System/Gl/ARB_fragment_program/VBOp_GenEnv2.fp'
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            logical = root / name
            logical.parent.mkdir(parents=True)
            disc = logical.with_name('VBOp_Genenv2.fp')
            disc.write_bytes(b'disc')
            self.assertEqual(fragment_asset(root, name).read_bytes(), b'disc')
            if not logical.exists():  # Case-sensitive volume
                logical.write_bytes(b'exact')
                self.assertEqual(fragment_asset(root, name).read_bytes(), b'exact')
            self.assertIn(name, ASSETS)
            self.assertIn('VBOp_GenEnv2', VARIANTS)

    def test_changed_asset_rejected_before_output(self):
        with tempfile.TemporaryDirectory() as directory:
            game = Path(directory) / 'game'
            output = Path(directory) / 'out'
            for name in ASSETS:
                path = game / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(fragment_asset(ROOT / 'Darkness', name).read_bytes())
            changed = game / next(iter(ASSETS))
            changed.write_bytes(changed.read_bytes() + b'\n# altered\n')
            result = subprocess.run([sys.executable, str(ROOT / 'tools/compile_world_fragment.py'),
                                     '--game-dir', str(game), '--output-dir', str(output)], capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(b'Original shader asset changed', result.stderr)
            self.assertFalse(output.exists())


if __name__ == '__main__':
    unittest.main()
