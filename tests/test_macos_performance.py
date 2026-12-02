"""Reject misleading frame-rate claims using synthetic benchmark evidence."""
from pathlib import Path
from contextlib import redirect_stderr, redirect_stdout
import io
import json
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from analyze_macos_performance import analyze
import analyze_macos_performance as performance


def proof(frame_id):
    return {'epoch': 1, 'frame_id': frame_id, 'known': True, 'sealed': True, 'cancelled': False,
            'complete': True, 'reasons': 0,
            'counts': {'attempted': 1, 'accepted': 1, 'safe_empty': 0, 'fallback': 0,
                       'rejected': 0, 'unknown': 0, 'outstanding': 0}}


def capture(fps=300, seconds=60, width=2560):
    return [{'type': 'frame', 'frame_id': index + 1,
             'timestamp_ns': index * 1_000_000_000 // fps,
             'render_width': width, 'render_height': 1440, 'world': True, 'gui_active': False,
             'gameplay': True, 'lifecycle_schema': 2, 'guest_frame_id': index + 1,
             'lifecycle_known': True, 'lifecycle_identity_consistent': True, 'lifecycle_update_fresh': True,
             'lifecycle_first_sequence': index * 2 + 2, 'lifecycle_sequence': index * 2 + 2,
             'lifecycle_completed_sequence': index * 2 + 2,
             'lifecycle_updating': False, 'lifecycle_preloading': False, 'lifecycle_pending_callback': False,
             'lifecycle_client_inactive': False, 'lifecycle_client_gui': False, 'lifecycle_client_gui_owner': False,
             'lifecycle_player_ready': True, 'lifecycle_crossed_blocked_update': False,
             'video_provenance_known': True, 'video_active': False,
             'integrity_schema': 1, 'integrity_epoch': 1,
             'source_integrity': proof(index + 1), 'encode_integrity': proof(index + 1),
             'completed_integrity': proof(index + 1), 'gpu_success': True,
             'gpu_ms': 1.5, 'completed_gpu_frame': index + 1,
             'cpu_pump_ms': .05, 'queue_wait_ms': .1, 'cpu_render_ms': .8, 'present_ms': .05}
            for index in range(fps * seconds + 1)]


class MacPerformanceTests(unittest.TestCase):
    def test_incomplete_or_unknown_work_cannot_qualify(self):
        for fault in ('historical', 'source_loss', 'encode_reject', 'open_ticket', 'wrong_epoch', 'unknown',
                      'zero_world_work', 'unsafe_reason', 'unbalanced', 'gpu_error', 'gpu_mismatch'):
            with self.subTest(fault=fault):
                records = capture(seconds=1)
                for item in records:
                    if fault == 'historical':
                        for key in ('integrity_schema', 'source_integrity', 'encode_integrity', 'completed_integrity', 'gpu_success'):
                            item.pop(key)
                    elif fault == 'wrong_epoch':
                        item['source_integrity']['epoch'] = 2
                    elif fault == 'gpu_error':
                        item['gpu_success'] = False
                    elif fault == 'gpu_mismatch':
                        item['completed_integrity']['counts']['attempted'] = 2
                        item['completed_integrity']['counts']['accepted'] = 2
                    elif fault == 'unknown':
                        item['source_integrity']['known'] = False
                    else:
                        p = item['encode_integrity'] if fault == 'encode_reject' else item['source_integrity']
                        if fault == 'source_loss' or fault == 'encode_reject':
                            p['counts']['accepted'] = 0
                            p['counts']['rejected'] = 1
                        elif fault == 'open_ticket':
                            p['counts']['accepted'] = 0
                            p['counts']['outstanding'] = 1
                        elif fault == 'zero_world_work':
                            p['counts']['attempted'] = p['counts']['accepted'] = 0
                        elif fault == 'unsafe_reason':
                            p['reasons'] = 8  # Accepted+unsupported must still fail.
                        else:
                            p['counts']['attempted'] = 0
                result = analyze(records, warmup_seconds=0, duration_seconds=1)
                self.assertEqual(result['integrity_exclusion_counts']['unqualified_frames'], len(records))
                self.assertEqual(result['average_unique_fps'], 300)
                self.assertFalse(result['steady_300fps_1440p_verified'])

    def test_equivalent_fallback_and_safe_empty_do_not_drop_work(self):
        records = capture(seconds=1)
        for item in records:
            for key in ('source_integrity', 'encode_integrity', 'completed_integrity'):
                p = item[key]['counts']
                p.update(attempted=2, accepted=1, fallback=1, safe_empty=1)
        result = analyze(records, warmup_seconds=0, duration_seconds=1)
        self.assertEqual(result['integrity_exclusion_counts']['unqualified_frames'], 0)

    def test_conflicting_gpu_proof_cannot_borrow_a_clean_frame_proof(self):
        records = capture(seconds=1)
        changed = proof(5)
        changed['counts'].update(attempted=2, accepted=2)
        records.append({'type': 'gpu', 'frame_id': 5, 'gpu_ms': 1.5, 'integrity_schema': 1,
                        'integrity_epoch': 1, 'gpu_success': True, 'encode_integrity': changed})
        result = analyze(records, warmup_seconds=0, duration_seconds=1)
        self.assertEqual(result['integrity_exclusion_counts']['gpu_proof_invalid_or_conflicting'], 1)
        self.assertEqual(result['integrity_exclusion_counts']['unqualified_frames'], 1)

    def test_completed_safe_update_during_streamed_frame_can_qualify(self):
        records = capture()
        for index, item in enumerate(records):
            item['lifecycle_first_sequence'] = max(1, index * 2)
            item['lifecycle_update_overlap'] = True
        result = analyze(records, warmup_seconds=0)
        self.assertTrue(result['steady_300fps_1440p_verified'], result['reasons'])

    def test_replayed_completed_update_cannot_qualify_even_after_video(self):
        records = capture(seconds=1)
        for item in records:
            item['lifecycle_first_sequence'] = item['lifecycle_sequence'] = item['lifecycle_completed_sequence'] = 2
        records[0]['video_active'] = True
        records[0]['gameplay'] = False
        result = analyze(records, warmup_seconds=0, duration_seconds=1)
        self.assertEqual(result['measurement_scope'], 'unqualified_world')
        self.assertEqual(result['lifecycle_exclusion_counts']['sequence_not_fresh'], len(records) - 1)

    def test_loading_video_unknown_and_unready_cannot_qualify(self):
        invalid = {'lifecycle_known': False, 'lifecycle_preloading': True,
                   'lifecycle_pending_callback': True, 'lifecycle_client_inactive': True,
                   'lifecycle_client_gui': True, 'lifecycle_client_gui_owner': True,
                   'lifecycle_player_ready': False, 'lifecycle_updating': True,
                   'lifecycle_crossed_blocked_update': True, 'lifecycle_identity_consistent': False,
                   'lifecycle_update_fresh': False,
                   'video_provenance_known': False, 'video_active': True}
        for field, value in invalid.items():
            with self.subTest(field=field):
                records = capture(seconds=1)
                for item in records:
                    item[field] = value
                result = analyze(records, warmup_seconds=0, duration_seconds=1)
                self.assertEqual(result['unqualified_world_sample_count'], len(records))
                self.assertEqual(result['measurement_scope'], 'unqualified_world')

    def test_later_lifecycle_or_legacy_scenario_cannot_requalify_queued_frame(self):
        for fault in ('different_frame', 'no_lifecycle', 'inverted_sequences', 'stale_sequence'):
            with self.subTest(fault=fault):
                records = capture(seconds=1)
                for item in records:
                    if fault == 'different_frame':
                        item['guest_frame_id'] += 1
                    elif fault == 'inverted_sequences':
                        item['lifecycle_first_sequence'] = item['lifecycle_sequence'] + 1
                    elif fault == 'stale_sequence':
                        item['lifecycle_first_sequence'] = item['lifecycle_sequence'] = 2
                    else:
                        for field in list(item):
                            if field.startswith('lifecycle_') or field.startswith('video_'):
                                item.pop(field)
                records.insert(0, {'type': 'run', 'scenario': 'gameplay', 'gui_active': False})
                result = analyze(records, warmup_seconds=0, duration_seconds=1)
                self.assertEqual(result['measurement_scope'], 'unqualified_world')

    def test_complete_unique_native_300fps_stream_qualifies(self):
        result = analyze(capture(), warmup_seconds=0)
        self.assertTrue(result['steady_300fps_1440p_verified'], result['reasons'])
        self.assertEqual(result['unique_world_frames'], 18_000)
        self.assertEqual(result['average_unique_fps'], 300)
        self.assertEqual(result['minimum_rolling_1s']['fps'], 300)

    def test_duplicate_presented_ids_cannot_inflate_60fps_game(self):
        slow = capture(fps=60)
        repeated = [dict(item) for item in slow for _ in range(5)]
        result = analyze(repeated, warmup_seconds=0)
        self.assertFalse(result['steady_300fps_1440p_verified'])
        self.assertEqual(result['average_unique_fps'], 60)
        self.assertGreater(result['duplicate_id_count'], 0)

    def test_lower_resolution_cannot_qualify(self):
        records = capture()
        records[9000]['render_height'] = 720
        result = analyze(records, warmup_seconds=0)
        self.assertEqual(result['dimension_mismatch_count'], 1)
        self.assertFalse(result['steady_300fps_1440p_verified'])

    def test_3d_menu_world_meshes_cannot_qualify_as_gameplay(self):
        records = capture()
        for item in records:
            item['gui_active'] = True
        result = analyze(records, warmup_seconds=0)
        self.assertEqual(result['average_unique_fps'], 300)
        self.assertEqual(result['measurement_scope'], 'unqualified_world')
        self.assertFalse(result['steady_300fps_1440p_verified'])

    def test_world_flag_without_explicit_gui_evidence_cannot_qualify(self):
        records = capture()
        for item in records:
            item.pop('gui_active')
        result = analyze(records, warmup_seconds=0)
        self.assertFalse(result['steady_300fps_1440p_verified'])

    def test_high_average_does_not_hide_one_second_stall(self):
        records = capture(fps=360)
        records = [item for item in records if not 20_000_000_000 < item['timestamp_ns'] < 21_000_000_000]
        # IDs are reissued here to isolate delivery pacing from missing-log evidence.
        for index, item in enumerate(records):
            item['frame_id'] = item['completed_gpu_frame'] = index + 1
        result = analyze(records, warmup_seconds=0)
        self.assertGreater(result['average_unique_fps'], 300)
        self.assertLess(result['minimum_rolling_1s']['fps'], 300)
        self.assertFalse(result['steady_300fps_1440p_verified'])

    def test_short_run_is_reported_incomplete(self):
        result = analyze(capture(seconds=5), warmup_seconds=0)
        self.assertEqual(result['status'], 'incomplete')
        self.assertEqual(result['observed_duration_seconds'], 5)
        self.assertFalse(result['steady_300fps_1440p_verified'])

    def test_warmup_begins_at_first_world_frame(self):
        records = capture(seconds=71)
        for item in records:
            item['world'] = item['timestamp_ns'] >= 1_000_000_000
        result = analyze(records, warmup_seconds=10)
        self.assertEqual(result['window_start_ns'], 11_000_000_000)
        self.assertTrue(result['steady_300fps_1440p_verified'], result['reasons'])

    def test_delayed_gpu_timings_join_the_completed_id(self):
        records = capture()
        for item in records:
            item.pop('gpu_ms')
            item.pop('completed_gpu_frame')
        records.extend({'type': 'gpu', 'frame_id': item['frame_id'], 'gpu_ms': 2.25,
                        'integrity_schema': 1, 'integrity_epoch': 1, 'gpu_success': True,
                        'encode_integrity': proof(item['frame_id'])}
                       for item in list(records))
        result = analyze(records, warmup_seconds=0)
        self.assertEqual(result['gpu']['timings']['mean_ms'], 2.25)
        self.assertTrue(result['steady_300fps_1440p_verified'], result['reasons'])

    def test_cpu_enqueue_rate_without_gpu_completions_cannot_qualify(self):
        records = capture()
        for item in records:
            item['completed_gpu_frame'] = 1
        result = analyze(records, warmup_seconds=0)
        self.assertGreater(result['gpu']['missing_completion_count'], 0)
        self.assertFalse(result['steady_300fps_1440p_verified'])

    def test_dropped_completions_and_contradictory_provenance_cannot_qualify(self):
        for contradiction in ('dropped_gpu', 'source_revision', 'run_resolution'):
            with self.subTest(contradiction=contradiction):
                records = capture()
                metadata = {'type': 'run', 'platform': 'macos-arm64',
                            'render_width': 2560, 'render_height': 1440,
                            'source_revision': 'measured-commit'}
                if contradiction == 'dropped_gpu':
                    records[-1]['gpu_completion_records_dropped'] = 1
                elif contradiction == 'source_revision':
                    records[9000]['source_revision'] = 'different-commit'
                else:
                    metadata['render_height'] = 720
                records.insert(0, metadata)
                result = analyze(records, warmup_seconds=0)
                self.assertFalse(result['steady_300fps_1440p_verified'])
                self.assertTrue(result['gpu_completion_records_dropped'] or result['source_metadata_mismatches'])


class MacPerformanceTargetTests(unittest.TestCase):
    def test_native_144fps_passes_requested_target_but_not_default_300(self):
        records = capture(fps=144)
        result = analyze(records, warmup_seconds=0, target_fps=144)
        self.assertTrue(result['steady_target_fps_1440p_verified'], result['reasons'])
        self.assertFalse(result['steady_300fps_1440p_verified'])
        self.assertEqual(result['target']['fps'], 144)
        self.assertEqual(result['target']['interval_budget_ms'], 1000 / 144)
        self.assertEqual(result['target']['p99_limit_ms'], 6.944445)
        self.assertLess(result['target']['p99_limit_ms'] - 1000 / 144, 0.000001)
        self.assertEqual(result['average_unique_fps'], 144)
        self.assertEqual(result['minimum_rolling_1s']['fps'], 144)
        legacy = analyze(records, warmup_seconds=0)
        self.assertFalse(legacy['steady_target_fps_1440p_verified'])
        self.assertFalse(legacy['steady_300fps_1440p_verified'])
        self.assertIn('Average unique world-frame rate is below 300 FPS.', legacy['reasons'])
        default = analyze(capture(), warmup_seconds=0)
        self.assertTrue(default['steady_target_fps_1440p_verified'])
        self.assertTrue(default['steady_300fps_1440p_verified'])
        self.assertEqual(default['target']['p99_limit_ms'], 3.334)

    def test_fractional_positive_target_is_not_rounded_to_an_integer(self):
        result = analyze(capture(fps=144), warmup_seconds=0, target_fps=143.5)
        self.assertTrue(result['steady_target_fps_1440p_verified'], result['reasons'])
        self.assertEqual(result['target']['fps'], 143.5)
        self.assertEqual(result['target']['interval_budget_ms'], 1000 / 143.5)
        self.assertFalse(result['steady_300fps_1440p_verified'])

    def test_below_144_average_and_rolling_fail(self):
        result = analyze(capture(fps=143), warmup_seconds=0, target_fps=144)
        self.assertFalse(result['steady_target_fps_1440p_verified'])
        self.assertEqual(result['average_unique_fps'], 143)
        self.assertEqual(result['minimum_rolling_1s']['fps'], 143)
        self.assertIn('Average unique world-frame rate is below 144 FPS.', result['reasons'])
        self.assertIn('Minimum rolling one-second unique frame rate is below 144 FPS.', result['reasons'])

    def test_high_average_and_good_p99_cannot_hide_a_rolling_gap_at_144(self):
        records = [item for item in capture(fps=180)
                   if not 20_000_000_000 < item['timestamp_ns'] < 21_000_000_000]
        # Reissue every owned identity together to isolate pacing, not lost logs.
        for frame_id, item in enumerate(records, 1):
            item['frame_id'] = item['guest_frame_id'] = item['completed_gpu_frame'] = frame_id
            for key in ('source_integrity', 'encode_integrity', 'completed_integrity'):
                item[key]['frame_id'] = frame_id
        result = analyze(records, warmup_seconds=0, target_fps=144)
        self.assertGreater(result['average_unique_fps'], 144)
        self.assertLessEqual(result['intervals']['p99_ms'], result['target']['p99_limit_ms'])
        self.assertEqual(result['integrity_exclusion_counts']['unqualified_frames'], 0)
        self.assertEqual(result['missing_id_count'], 0)
        self.assertLess(result['minimum_rolling_1s']['fps'], 144)
        self.assertEqual(result['reasons'], ['Minimum rolling one-second unique frame rate is below 144 FPS.'])
        self.assertFalse(result['steady_target_fps_1440p_verified'])

    def test_144_p99_fails_despite_high_average_and_rolling(self):
        records = capture(fps=160)
        # Alternate 7ms/5.5ms: exactly160 frames in every full second, p99=7ms.
        for index, item in enumerate(records):
            item['timestamp_ns'] = (index // 2) * 12_500_000 + (7_000_000 if index % 2 else 0)
        result = analyze(records, warmup_seconds=0, target_fps=144)
        self.assertEqual(result['average_unique_fps'], 160)
        self.assertEqual(result['minimum_rolling_1s']['fps'], 160)
        self.assertEqual(result['intervals']['p99_ms'], 7)
        self.assertEqual(result['integrity_exclusion_counts']['unqualified_frames'], 0)
        self.assertEqual(result['reasons'], ['99th-percentile world-frame interval exceeds 6.944445 ms.'])
        self.assertFalse(result['steady_target_fps_1440p_verified'])

    def test_144_p99_allows_only_one_nanosecond_quantization_ceiling(self):
        for long_interval_ns, qualifies in ((6_944_445, True), (6_944_446, False)):
            with self.subTest(long_interval_ns=long_interval_ns):
                records = capture(fps=160)
                for index, item in enumerate(records):
                    item['timestamp_ns'] = ((index // 2) * 12_500_000 +
                                            (long_interval_ns if index % 2 else 0))
                result = analyze(records, warmup_seconds=0, target_fps=144)
                self.assertEqual(result['average_unique_fps'], 160)
                self.assertEqual(result['minimum_rolling_1s']['fps'], 160)
                self.assertEqual(result['intervals']['p99_ms'], long_interval_ns / 1_000_000)
                self.assertEqual(result['target']['p99_limit_ms'], 6.944445)
                self.assertEqual(result['steady_target_fps_1440p_verified'], qualifies)
                self.assertFalse(result['steady_300fps_1440p_verified'])
                self.assertEqual(len(result['reasons']), 0 if qualifies else 1)

    def test_target_144_retains_proof_lifecycle_dimensions_and_unique_frame_gates(self):
        self.assertTrue(analyze(capture(fps=160), warmup_seconds=0,
                                target_fps=144)['steady_target_fps_1440p_verified'])
        faults = ('source_loss', 'encode_unknown', 'gpu_error', 'gpu_missing', 'preload',
                  'video', 'unknown_lifecycle', 'gui', 'resolution', 'duplicate', 'missing_id')
        for fault in faults:
            with self.subTest(fault=fault):
                records = capture(fps=160)
                item = records[4000]
                if fault == 'source_loss':
                    item['source_integrity']['counts'].update(accepted=0, rejected=1)
                elif fault == 'encode_unknown':
                    item['encode_integrity']['known'] = False
                elif fault == 'gpu_error':
                    item['gpu_success'] = False
                elif fault == 'gpu_missing':
                    item['completed_gpu_frame'] = None
                elif fault == 'preload':
                    item['lifecycle_preloading'] = True
                elif fault == 'video':
                    item['video_active'] = True
                elif fault == 'unknown_lifecycle':
                    item['lifecycle_known'] = False
                elif fault == 'gui':
                    item['gui_active'] = True
                elif fault == 'resolution':
                    item['render_height'] = 720
                elif fault == 'duplicate':
                    records.append(dict(item))
                else:
                    records.pop(4000)
                result = analyze(records, warmup_seconds=0, target_fps=144)
                self.assertEqual(result['status'], 'complete')
                self.assertGreater(result['average_unique_fps'], 144)
                self.assertFalse(result['steady_target_fps_1440p_verified'], fault)
                self.assertTrue(result['reasons'])
                self.assertFalse(result['steady_300fps_1440p_verified'])

    def test_144_does_not_shorten_required_measurement_or_qualify_empty_capture(self):
        result = analyze(capture(fps=144, seconds=5), warmup_seconds=0,
                         duration_seconds=5, target_fps=144)
        self.assertEqual(result['status'], 'complete')
        self.assertIn('A steady-144 qualification requires at least 60 seconds of measurement.', result['reasons'])
        self.assertFalse(result['steady_target_fps_1440p_verified'])
        empty = analyze([], target_fps=144)
        self.assertFalse(empty['steady_target_fps_1440p_verified'])
        self.assertFalse(empty['steady_300fps_1440p_verified'])
        self.assertEqual(empty['target']['fps'], 144)

    def test_invalid_api_targets_are_rejected(self):
        for target in (0, -144, float('nan'), float('inf'), -float('inf'), True,
                       None, '144', 10 ** 400, 5e-324):
            with self.subTest(target=target):
                with self.assertRaises(ValueError):
                    analyze([], target_fps=target)

    def test_cli_target_reaches_canonical_report(self):
        output = io.StringIO()
        with patch.object(sys, 'argv', ['analyze_macos_performance.py', 'capture.jsonl',
                                       '--warmup-seconds', '0', '--target-fps', '144']), \
                patch.object(performance, 'load_records', return_value=capture(fps=144)), \
                redirect_stdout(output):
            self.assertEqual(performance.main(), 0)
        result = json.loads(output.getvalue())
        self.assertTrue(result['steady_target_fps_1440p_verified'], result['reasons'])
        self.assertFalse(result['steady_300fps_1440p_verified'])
        self.assertEqual(result['target']['fps'], 144)

    def test_cli_invalid_targets_fail_before_reading_capture(self):
        for target in ('0', '-1', 'nan', 'inf', '-inf', 'not-a-number'):
            with self.subTest(target=target), \
                    patch.object(sys, 'argv', ['analyze_macos_performance.py', 'capture.jsonl',
                                             '--target-fps=' + target]), \
                    patch.object(performance, 'load_records') as load, \
                    redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as raised:
                performance.main()
            self.assertEqual(raised.exception.code, 2)
            load.assert_not_called()


class MacPerformanceWidthTests(unittest.TestCase):
    def test_ultrawide_requires_explicit_matching_target_and_native_metadata(self):
        records = capture(fps=144, width=3440)
        records.insert(0, {'type': 'run', 'platform': 'macos-arm64', 'render_width': 3440,
                           'render_height': 1440, 'guest_width': 1720, 'guest_height': 720,
                           'scale': 2})
        result = analyze(records, warmup_seconds=0, target_fps=144, target_width=3440)
        self.assertTrue(result['steady_target_fps_1440p_verified'], result['reasons'])
        self.assertFalse(result['steady_300fps_1440p_verified'])
        self.assertEqual(result['target']['render_width'], 3440)
        self.assertEqual(result['target']['render_height'], 1440)
        self.assertEqual(result['observed_render_dimensions'], [(3440, 1440)])
        self.assertEqual(result['source_metadata_mismatches'], [])
        default = analyze(records, warmup_seconds=0, target_fps=144)
        self.assertFalse(default['steady_target_fps_1440p_verified'])
        self.assertEqual(default['target']['render_width'], 2560)
        self.assertEqual(default['dimension_mismatch_count'], len(records) - 1)
        self.assertIn('Run render_width metadata is not 2560.', default['reasons'])
        records[0]['guest_width'] = 1280
        wrong_guest = analyze(records, warmup_seconds=0, target_fps=144, target_width=3440)
        self.assertFalse(wrong_guest['steady_target_fps_1440p_verified'])
        self.assertEqual(wrong_guest['dimension_mismatch_count'], 0)
        self.assertIn('Run guest_width, scale and render_width metadata disagree.', wrong_guest['reasons'])

    def test_legacy_300_key_never_certifies_ultrawide(self):
        result = analyze(capture(width=3440), warmup_seconds=0, target_width=3440)
        self.assertTrue(result['steady_target_fps_1440p_verified'], result['reasons'])
        self.assertFalse(result['steady_300fps_1440p_verified'])
        self.assertEqual(result['target']['fps'], 300)
        wrong_width = analyze(capture(fps=144), warmup_seconds=0,
                              target_fps=144, target_width=3440)
        self.assertFalse(wrong_width['steady_target_fps_1440p_verified'])
        self.assertEqual(wrong_width['dimension_mismatch_count'], 8641)
        self.assertIn('8641 world samples do not render at 3440x1440.', wrong_width['reasons'])

    def test_ultrawide_keeps_owned_proof_lifecycle_and_resolution_gates(self):
        for fault in ('source', 'encode', 'gpu_failed', 'gpu_missing', 'lifecycle', 'height', 'width'):
            with self.subTest(fault=fault):
                records = capture(fps=160, width=3440)
                item = records[4000]
                if fault == 'source':
                    item['source_integrity']['counts'].update(accepted=0, rejected=1)
                elif fault == 'encode':
                    item['encode_integrity']['known'] = False
                elif fault == 'gpu_failed':
                    item['gpu_success'] = False
                elif fault == 'gpu_missing':
                    item['completed_gpu_frame'] = None
                elif fault == 'lifecycle':
                    item['lifecycle_preloading'] = True
                elif fault == 'height':
                    item['render_height'] = 720
                else:
                    item['render_width'] = 2560
                result = analyze(records, warmup_seconds=0, target_fps=144, target_width=3440)
                self.assertGreater(result['average_unique_fps'], 144)
                self.assertFalse(result['steady_target_fps_1440p_verified'], fault)
                self.assertTrue(result['reasons'])

    def test_ultrawide_keeps_duration_rolling_and_p99_requirements(self):
        short = analyze(capture(fps=144, seconds=5, width=3440), warmup_seconds=0,
                        duration_seconds=5, target_fps=144, target_width=3440)
        self.assertFalse(short['steady_target_fps_1440p_verified'])
        self.assertIn('A steady-144 qualification requires at least 60 seconds of measurement.', short['reasons'])
        slow = analyze(capture(fps=143, width=3440), warmup_seconds=0,
                       target_fps=144, target_width=3440)
        self.assertFalse(slow['steady_target_fps_1440p_verified'])
        self.assertIn('Minimum rolling one-second unique frame rate is below 144 FPS.', slow['reasons'])
        records = capture(fps=160, width=3440)
        for index, item in enumerate(records):
            item['timestamp_ns'] = (index // 2) * 12_500_000 + (7_000_000 if index % 2 else 0)
        p99 = analyze(records, warmup_seconds=0, target_fps=144, target_width=3440)
        self.assertEqual(p99['average_unique_fps'], 160)
        self.assertEqual(p99['minimum_rolling_1s']['fps'], 160)
        self.assertEqual(p99['reasons'], ['99th-percentile world-frame interval exceeds 6.944445 ms.'])
        self.assertFalse(p99['steady_target_fps_1440p_verified'])

    def test_invalid_widths_fail_before_reading_capture(self):
        for width in (0, -3440, 3440.0, True, None, '3440', float('nan'), float('inf')):
            with self.subTest(width=width), self.assertRaises(ValueError):
                analyze([], target_width=width)
        for width in ('0', '-1', '3440.0', 'nan', 'inf', 'True'):
            with self.subTest(cli_width=width), \
                    patch.object(sys, 'argv', ['analyze_macos_performance.py', 'capture.jsonl',
                                             '--target-width=' + width]), \
                    patch.object(performance, 'load_records') as load, \
                    redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as raised:
                performance.main()
            self.assertEqual(raised.exception.code, 2)
            load.assert_not_called()

    def test_cli_ultrawide_target_reaches_report(self):
        output = io.StringIO()
        with patch.object(sys, 'argv', ['analyze_macos_performance.py', 'capture.jsonl',
                                       '--warmup-seconds', '0', '--target-fps', '144',
                                       '--target-width', '3440']), \
                patch.object(performance, 'load_records', return_value=capture(fps=144, width=3440)), \
                redirect_stdout(output):
            self.assertEqual(performance.main(), 0)
        result = json.loads(output.getvalue())
        self.assertTrue(result['steady_target_fps_1440p_verified'], result['reasons'])
        self.assertFalse(result['steady_300fps_1440p_verified'])
        self.assertEqual(result['target']['render_width'], 3440)
        self.assertEqual(result['observed_render_dimensions'], [[3440, 1440]])


class MacPerformanceBuildOptimizationTests(unittest.TestCase):
    @staticmethod
    def optimization(mode='OFF'):
        return {'pgo_mode': mode, 'profile_sha256': '0123456789abcdef' * 4 if mode == 'USE' else 'none',
                'instrumented': mode == 'GENERATE'}

    def test_legacy_absent_and_valid_uninstrumented_builds_can_qualify(self):
        frames = capture(fps=144, width=3440)
        for mode in (None, 'OFF', 'USE'):
            with self.subTest(mode=mode):
                run = {'type': 'run'}
                if mode is not None:
                    run['build_optimization'] = self.optimization(mode)
                result = analyze([run, *frames], warmup_seconds=0, target_fps=144, target_width=3440)
                self.assertTrue(result['steady_target_fps_1440p_verified'], result['reasons'])
                self.assertEqual(result['source_metadata_mismatches'], [])
                self.assertEqual(result['metadata'], [run])
                self.assertEqual(result['average_unique_fps'], 144)

    def test_generate_diagnostic_never_qualifies_an_otherwise_passing_capture(self):
        records = [{'type': 'run', 'build_optimization': self.optimization('GENERATE')},
                   *capture(fps=144, width=3440)]
        result = analyze(records, warmup_seconds=0, target_fps=144, target_width=3440)
        self.assertEqual(result['average_unique_fps'], 144)
        self.assertEqual(result['integrity_exclusion_counts']['unqualified_frames'], 0)
        self.assertEqual(result['unqualified_world_sample_count'], 0)
        self.assertEqual(result['reasons'], ['PGO GENERATE captures are instrumented diagnostics and cannot qualify.'])
        self.assertFalse(result['steady_target_fps_1440p_verified'])
        self.assertFalse(result['steady_300fps_1440p_verified'])

    def test_malformed_or_inconsistent_build_provenance_fails_closed(self):
        frames = capture(fps=144, width=3440)
        malformed = [None, [], {}, {'pgo_mode': 'OFF'},
                     {**self.optimization(), 'extra': 'unknown'},
                     {**self.optimization(), 'pgo_mode': 'off'},
                     {**self.optimization(), 'pgo_mode': []},
                     {**self.optimization(), 'instrumented': 0},
                     {**self.optimization(), 'instrumented': True},
                     {**self.optimization(), 'profile_sha256': None},
                     {**self.optimization(), 'profile_sha256': 'a' * 64},
                     {**self.optimization('USE'), 'profile_sha256': 'none'},
                     {**self.optimization('USE'), 'profile_sha256': 'A' * 64},
                     {**self.optimization('USE'), 'profile_sha256': 'g' * 64},
                     {**self.optimization('USE'), 'profile_sha256': 'a' * 63},
                     {**self.optimization('USE'), 'profile_sha256': 'a' * 65},
                     {**self.optimization('USE'), 'instrumented': True},
                     {**self.optimization('GENERATE'), 'instrumented': False},
                     {**self.optimization('GENERATE'), 'profile_sha256': 'a' * 64}]
        for optimization in malformed:
            with self.subTest(optimization=optimization):
                result = analyze([{'type': 'run', 'build_optimization': optimization}, *frames],
                                 warmup_seconds=0, target_fps=144, target_width=3440)
                self.assertFalse(result['steady_target_fps_1440p_verified'])
                self.assertTrue(result['source_metadata_mismatches'])
                self.assertEqual(result['average_unique_fps'], 144)
                self.assertEqual(result['integrity_exclusion_counts']['unqualified_frames'], 0)

    def test_mixed_run_provenance_or_contradictory_frame_metadata_cannot_qualify(self):
        frames = capture(fps=144, width=3440)
        off = {'type': 'run', 'build_optimization': self.optimization()}
        for other in ({'type': 'run'}, {'type': 'run', 'build_optimization': self.optimization('USE')},
                      {'type': 'run', 'build_optimization': {**self.optimization('USE'), 'profile_sha256': 'b' * 64}}):
            with self.subTest(other=other):
                result = analyze([off, other, *frames], warmup_seconds=0,
                                 target_fps=144, target_width=3440)
                self.assertFalse(result['steady_target_fps_1440p_verified'])
                self.assertTrue(result['source_metadata_mismatches'])
        # Matching repeated metadata is harmless; independently valid but
        # contradictory frame provenance must not borrow the run's identity.
        result = analyze([off, dict(off), *frames], warmup_seconds=0,
                         target_fps=144, target_width=3440)
        self.assertTrue(result['steady_target_fps_1440p_verified'], result['reasons'])
        frames[4000]['build_optimization'] = self.optimization('USE')
        result = analyze([off, *frames], warmup_seconds=0, target_fps=144, target_width=3440)
        self.assertFalse(result['steady_target_fps_1440p_verified'])
        self.assertIn('frame source metadata disagrees with run build_optimization.', result['reasons'])


class MacPerformanceDisplayPrecisionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.frames = capture(fps=144, width=3440)

    @staticmethod
    def precision(mode='original10'):
        fmt = 90 if mode == 'original10' else 70
        return {'mode': mode, 'target_format': fmt, 'calibrated_format': fmt}

    def report(self, runs=(), frames=None, require=True):
        return analyze([*runs, *(self.frames if frames is None else frames)],
                       warmup_seconds=0, target_fps=144, target_width=3440,
                       require_original_display_precision=require)

    def test_historical_defaults_do_not_invent_a_precision_requirement(self):
        for run in (None, {'type': 'run'},
                    {'type': 'run', 'display_precision': self.precision('compatibility8')}):
            with self.subTest(run=run):
                result = self.report([] if run is None else [run], require=False)
                self.assertTrue(result['steady_target_fps_1440p_verified'], result['reasons'])
                self.assertFalse(result['target']['require_original_display_precision'])
                self.assertIsNone(result['target']['required_display_precision'])
        historical = capture()
        self.assertTrue(analyze(historical, warmup_seconds=0)['steady_300fps_1440p_verified'])
        required = analyze(historical, warmup_seconds=0, require_original_display_precision=True)
        self.assertFalse(required['steady_300fps_1440p_verified'])
        self.assertTrue(required['source_metadata_mismatches'])

    def test_full_owned_original_precision_stream_qualifies_and_records_criterion(self):
        run = {'type': 'run', 'display_precision': self.precision()}
        result = self.report([run, dict(run)])
        self.assertTrue(result['steady_target_fps_1440p_verified'], result['reasons'])
        self.assertTrue(result['target']['require_original_display_precision'])
        self.assertEqual(result['target']['required_display_precision'], self.precision())
        self.assertEqual(result['average_unique_fps'], 144)
        self.assertEqual(result['source_metadata_mismatches'], [])
        self.assertEqual(result['integrity_exclusion_counts']['unqualified_frames'], 0)
        self.assertEqual(result['gpu']['missing_completion_count'], 0)

    def test_explicit_original_requirement_rejects_missing_or_compatibility_metadata(self):
        for runs in ([], [{'type': 'run'}],
                     [{'type': 'run', 'display_precision': self.precision('compatibility8')}]):
            with self.subTest(runs=runs):
                result = self.report(runs)
                self.assertFalse(result['steady_target_fps_1440p_verified'])
                self.assertTrue(result['source_metadata_mismatches'])
                self.assertTrue(all('Original display precision' in reason for reason in result['reasons']))
                self.assertEqual(result['average_unique_fps'], 144)
                self.assertEqual(result['integrity_exclusion_counts']['unqualified_frames'], 0)

    def test_malformed_or_inconsistent_precision_fails_even_without_requirement(self):
        valid = self.precision()
        invalid = [None, [], {}, 'original10', {**valid, 'unexpected': 1},
                   {**valid, 'mode': 'requested10'}, {**valid, 'mode': True},
                   {**valid, 'mode': 'compatibility8'},
                   {**valid, 'target_format': 70}, {**valid, 'calibrated_format': 70},
                   {**valid, 'target_format': 90.0}, {**valid, 'calibrated_format': 90.0},
                   {**valid, 'target_format': '90'}, {**valid, 'calibrated_format': True}]
        for precision in invalid:
            with self.subTest(precision=precision):
                result = self.report([{'type': 'run', 'display_precision': precision}], require=False)
                self.assertFalse(result['steady_target_fps_1440p_verified'])
                self.assertTrue(result['source_metadata_mismatches'])
                self.assertEqual(result['average_unique_fps'], 144)

    def test_mixed_or_changed_precision_provenance_cannot_borrow_an_original_run(self):
        original = {'type': 'run', 'display_precision': self.precision()}
        for other in ({'type': 'run'},
                      {'type': 'run', 'display_precision': self.precision('compatibility8')}):
            with self.subTest(other=other):
                result = self.report([original, other], require=False)
                self.assertFalse(result['steady_target_fps_1440p_verified'])
                self.assertTrue(result['source_metadata_mismatches'])
        for kind in ('frame', 'gpu'):
            with self.subTest(kind=kind):
                if kind == 'frame':
                    frames = list(self.frames)
                    frames[4000] = dict(frames[4000], display_precision=self.precision('compatibility8'))
                else:
                    frames = [*self.frames, {'type': 'gpu', 'frame_id': 4001, 'gpu_ms': 1.5,
                        'integrity_schema': 1, 'integrity_epoch': 1, 'gpu_success': True,
                        'encode_integrity': proof(4001), 'display_precision': self.precision('compatibility8')}]
                result = self.report([original], frames=frames)
                self.assertFalse(result['steady_target_fps_1440p_verified'])
                self.assertIn(f'{kind} source metadata disagrees with run display_precision.', result['reasons'])
                self.assertEqual(result['integrity_exclusion_counts']['unqualified_frames'], 0)

    def test_display_metadata_on_a_frame_cannot_supply_missing_run_provenance(self):
        frames = list(self.frames)
        frames[4000] = dict(frames[4000], display_precision=self.precision())
        result = self.report(frames=frames)
        self.assertFalse(result['steady_target_fps_1440p_verified'])
        self.assertTrue(result['source_metadata_mismatches'])

    def test_diagnostic_requests_never_qualify_and_values_are_strict_booleans(self):
        for name in ('gpu_profiling_requested', 'trace_present_formats_requested',
                     'thread_runtime_diagnostics_requested', 'command_timeline_requested',
                     'missing_texture_trace_requested'):
            for value in (True, 0, 1, 2, 'false', None):
                with self.subTest(name=name, value=value):
                    run = {'type': 'run', 'display_precision': self.precision(), 'experiments': {name: value}}
                    result = self.report([run])
                    self.assertFalse(result['steady_target_fps_1440p_verified'])
                    self.assertTrue(any(name in reason for reason in result['reasons']))
                    self.assertEqual(result['average_unique_fps'], 144)
                    self.assertEqual(result['integrity_exclusion_counts']['unqualified_frames'], 0)
        for experiments in ({}, {'gpu_profiling_requested': False, 'trace_present_formats_requested': False,
                                  'thread_runtime_diagnostics_requested': False, 'command_timeline_requested': False,
                                  'missing_texture_trace_requested': False}):
            run = {'type': 'run', 'display_precision': self.precision(), 'experiments': experiments}
            result = self.report([run])
            self.assertTrue(result['steady_target_fps_1440p_verified'], result['reasons'])

    def test_absent_or_false_engine_profile_preserves_passing_capture(self):
        for run in ({'type': 'run', 'display_precision': self.precision()},
                    {'type': 'run', 'display_precision': self.precision(), 'engine_profile': False}):
            with self.subTest(run=run):
                result = self.report([run])
                self.assertTrue(result['steady_target_fps_1440p_verified'], result['reasons'])
                self.assertEqual(result['source_metadata_mismatches'], [])
                self.assertEqual(result['average_unique_fps'], 144)
                self.assertEqual(result['integrity_exclusion_counts']['unqualified_frames'], 0)
                self.assertEqual(result['gpu']['missing_completion_count'], 0)
        historical = self.report([{'type': 'run'}], require=False)
        self.assertTrue(historical['steady_target_fps_1440p_verified'], historical['reasons'])

    def test_engine_profile_diagnostics_and_wrong_types_keep_raw_evidence_but_cannot_qualify(self):
        baseline = self.report([{'type': 'run', 'display_precision': self.precision()}])
        self.assertTrue(baseline['steady_target_fps_1440p_verified'], baseline['reasons'])
        for value in (True, 0, 1, 0.0, 1.0, 'false', 'true', None, [], {}):
            with self.subTest(value=value):
                run = {'type': 'run', 'display_precision': self.precision(), 'engine_profile': value}
                result = self.report([run])
                reason = ('Run engine_profile=true is diagnostic and cannot qualify.' if value is True
                          else 'Run engine_profile must be a boolean.')
                self.assertFalse(result['steady_target_fps_1440p_verified'])
                self.assertEqual(result['reasons'], [reason])
                self.assertEqual(result['source_metadata_mismatches'], [reason])
                for key in ('average_unique_fps', 'unique_world_frames', 'intervals', 'gpu',
                            'integrity_exclusion_counts', 'lifecycle_exclusion_counts',
                            'unqualified_world_sample_count'):
                    self.assertEqual(result[key], baseline[key], key)

    def test_world_snapshot_cpu_is_strict_diagnostic_metadata_and_preserves_raw_evidence(self):
        run = {'type': 'run', 'display_precision': self.precision()}
        baseline = self.report([run])
        self.assertTrue(baseline['steady_target_fps_1440p_verified'], baseline['reasons'])
        for value in (True, 0, 1, 0.0, 1.0, 'false', 'true', None, [], {}):
            with self.subTest(value=value):
                diagnostic = dict(run, experiments={'world_snapshot_cpu_requested': value})
                result = self.report([diagnostic])
                reason = ('Run experiments.world_snapshot_cpu_requested=true is diagnostic and cannot qualify.'
                          if value is True else 'Run experiments.world_snapshot_cpu_requested must be a boolean.')
                self.assertFalse(result['steady_target_fps_1440p_verified'])
                self.assertEqual(result['reasons'], [reason])
                self.assertEqual(result['source_metadata_mismatches'], [reason])
                for key in ('average_unique_fps', 'unique_world_frames', 'intervals', 'gpu',
                            'integrity_exclusion_counts', 'lifecycle_exclusion_counts',
                            'unqualified_world_sample_count'):
                    self.assertEqual(result[key], baseline[key], key)

    def test_world_snapshot_cpu_false_or_absent_keeps_qualification_gates(self):
        for experiments in (None, {}, {'world_snapshot_cpu_requested': False}):
            run = {'type': 'run', 'display_precision': self.precision()}
            if experiments is not None:
                run['experiments'] = experiments
            with self.subTest(experiments=experiments):
                result = self.report([run])
                self.assertTrue(result['steady_target_fps_1440p_verified'], result['reasons'])
                self.assertEqual(result['source_metadata_mismatches'], [])
                self.assertEqual(result['average_unique_fps'], 144)
                self.assertEqual(result['gpu']['missing_completion_count'], 0)
        run = {'type': 'run', 'display_precision': self.precision(),
               'experiments': {'world_snapshot_cpu_requested': False}}
        faults = ({'source_integrity': dict(proof(4001), known=False)},
                  {'encode_integrity': dict(proof(4001), known=False)},
                  {'gpu_success': False}, {'completed_gpu_frame': None},
                  {'lifecycle_update_fresh': False}, {'render_width': 2560})
        for fault in faults:
            with self.subTest(fault=fault):
                frames = list(self.frames)
                frames[4000] = dict(frames[4000], **fault)
                result = self.report([run], frames=frames)
                self.assertFalse(result['steady_target_fps_1440p_verified'])
                self.assertEqual(result['source_metadata_mismatches'], [])

    def test_guest_thread_dispatch_trace_is_strict_diagnostic_and_keeps_raw_evidence(self):
        run = {'type': 'run', 'display_precision': self.precision()}
        baseline = self.report([run])
        self.assertTrue(baseline['steady_target_fps_1440p_verified'], baseline['reasons'])
        for value in (True, 0, 1, 0.0, 1.0, 'false', 'true', None, [], {}):
            with self.subTest(value=value):
                diagnostic = dict(run, experiments={'guest_thread_dispatch_trace_requested': value})
                result = self.report([diagnostic])
                reason = ('Run experiments.guest_thread_dispatch_trace_requested=true is diagnostic and cannot qualify.'
                          if value is True else 'Run experiments.guest_thread_dispatch_trace_requested must be a boolean.')
                self.assertFalse(result['steady_target_fps_1440p_verified'])
                self.assertEqual(result['reasons'], [reason])
                self.assertEqual(result['source_metadata_mismatches'], [reason])
                for key in ('average_unique_fps', 'unique_world_frames', 'intervals', 'gpu',
                            'integrity_exclusion_counts', 'lifecycle_exclusion_counts',
                            'unqualified_world_sample_count'):
                    self.assertEqual(result[key], baseline[key], key)

    def test_guest_thread_dispatch_trace_false_or_absent_preserves_all_gates(self):
        for experiments in (None, {}, {'guest_thread_dispatch_trace_requested': False},
                            {'missing_texture_trace_requested': False}):
            run = {'type': 'run', 'display_precision': self.precision()}
            if experiments is not None:
                run['experiments'] = experiments
            with self.subTest(experiments=experiments):
                result = self.report([run])
                self.assertTrue(result['steady_target_fps_1440p_verified'], result['reasons'])
                self.assertEqual(result['source_metadata_mismatches'], [])
                self.assertEqual(result['average_unique_fps'], 144)
                self.assertEqual(result['gpu']['missing_completion_count'], 0)
        run = {'type': 'run', 'display_precision': self.precision(),
               'experiments': {'guest_thread_dispatch_trace_requested': False,
                               'missing_texture_trace_requested': False}}
        faults = ({'source_integrity': dict(proof(4001), known=False)},
                  {'encode_integrity': dict(proof(4001), known=False)},
                  {'gpu_success': False}, {'completed_gpu_frame': None},
                  {'lifecycle_update_fresh': False}, {'render_width': 2560})
        for fault in faults:
            with self.subTest(fault=fault):
                frames = list(self.frames)
                frames[4000] = dict(frames[4000], **fault)
                result = self.report([run], frames=frames)
                self.assertFalse(result['steady_target_fps_1440p_verified'])
                self.assertEqual(result['source_metadata_mismatches'], [])

    def test_main_world_cpu_is_strict_diagnostic_and_keeps_raw_evidence(self):
        run = {'type': 'run', 'display_precision': self.precision()}
        baseline = self.report([run])
        self.assertTrue(baseline['steady_target_fps_1440p_verified'], baseline['reasons'])
        for value in (True, 0, 1, 0.0, 1.0, 'false', 'true', None, [], {}):
            with self.subTest(value=value):
                diagnostic = dict(run, experiments={'main_world_cpu_requested': value})
                result = self.report([diagnostic])
                reason = ('Run experiments.main_world_cpu_requested=true is diagnostic and cannot qualify.'
                          if value is True else 'Run experiments.main_world_cpu_requested must be a boolean.')
                self.assertFalse(result['steady_target_fps_1440p_verified'])
                self.assertEqual(result['reasons'], [reason])
                self.assertEqual(result['source_metadata_mismatches'], [reason])
                for key in ('average_unique_fps', 'unique_world_frames', 'intervals', 'gpu',
                            'integrity_exclusion_counts', 'lifecycle_exclusion_counts',
                            'unqualified_world_sample_count'):
                    self.assertEqual(result[key], baseline[key], key)

    def test_main_world_cpu_false_or_absent_preserves_all_gates(self):
        for experiments in (None, {}, {'main_world_cpu_requested': False}):
            run = {'type': 'run', 'display_precision': self.precision()}
            if experiments is not None:
                run['experiments'] = experiments
            with self.subTest(experiments=experiments):
                result = self.report([run])
                self.assertTrue(result['steady_target_fps_1440p_verified'], result['reasons'])
                self.assertEqual(result['source_metadata_mismatches'], [])
                self.assertEqual(result['average_unique_fps'], 144)
                self.assertEqual(result['gpu']['missing_completion_count'], 0)
        run = {'type': 'run', 'display_precision': self.precision(),
               'experiments': {'main_world_cpu_requested': False}}
        faults = ({'source_integrity': dict(proof(4001), known=False)},
                  {'encode_integrity': dict(proof(4001), known=False)},
                  {'gpu_success': False}, {'completed_gpu_frame': None},
                  {'lifecycle_update_fresh': False}, {'render_width': 2560})
        for fault in faults:
            with self.subTest(fault=fault):
                frames = list(self.frames)
                frames[4000] = dict(frames[4000], **fault)
                result = self.report([run], frames=frames)
                self.assertFalse(result['steady_target_fps_1440p_verified'])
                self.assertEqual(result['source_metadata_mismatches'], [])

    def test_precision_requirement_does_not_replace_other_qualification_gates(self):
        run = {'type': 'run', 'display_precision': self.precision()}
        frames = list(self.frames)
        frames[4000] = dict(frames[4000], gpu_success=False)
        result = self.report([run], frames=frames)
        self.assertFalse(result['steady_target_fps_1440p_verified'])
        self.assertEqual(result['source_metadata_mismatches'], [])
        self.assertEqual(result['integrity_exclusion_counts']['unqualified_frames'], 1)

    def test_cli_enables_original_requirement_and_rejects_nonboolean_api_options(self):
        run = {'type': 'run', 'display_precision': self.precision()}
        output = io.StringIO()
        with patch.object(sys, 'argv', ['analyze_macos_performance.py', 'capture.jsonl',
                                       '--warmup-seconds', '0', '--target-fps', '144',
                                       '--target-width', '3440', '--require-original-display-precision']), \
                patch.object(performance, 'load_records', return_value=[run, *self.frames]), \
                redirect_stdout(output):
            self.assertEqual(performance.main(), 0)
        result = json.loads(output.getvalue())
        self.assertTrue(result['steady_target_fps_1440p_verified'], result['reasons'])
        self.assertEqual(result['target']['required_display_precision'], self.precision())
        for value in (1, 0, 'False', None):
            with self.subTest(value=value), self.assertRaises(ValueError):
                analyze([], require_original_display_precision=value)


class OriginalSdkRenderMetricTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # Exactly 60 seconds otherwise passing the 120 FPS timing contract.
        # Re-rendering the same safe simulation state is intentional.
        cls.frames = []
        cls.gpus = []
        cls.bodies = []
        owner = {'native_thread_id': 0x100000001, 'context': 0x200000002,
                 'base': 0x300000003, 'device': 0x12340000}
        for frame in capture(fps=120, width=3440):
            fid = frame['frame_id'] + 1
            frame.update(frame_id=fid, guest_frame_id=fid, timestamp_ns=frame['timestamp_ns'] + 1_000_000_000,
                         completed_gpu_frame=fid, gameplay=False, lifecycle_eligible=False,
                         native_ui_safe=True,
                         lifecycle_update_fresh=False, lifecycle_updating=True,
                         lifecycle_first_sequence=2, lifecycle_sequence=2, lifecycle_completed_sequence=2)
            for name in ('source_integrity', 'encode_integrity', 'completed_integrity'):
                frame[name] = proof(fid)
                frame[name]['counts'].update(attempted=4, accepted=4)
            safety = {'schema': 2, 'frame_id': fid, 'first_sequence': 2, 'last_sequence': 2,
                      'first_completed_sequence': 2, 'completed_sequence': 2,
                      'application': 0x1000, 'client': 0x2000, 'player': 1,
                      'known': True, 'identity_consistent': True, 'update_fresh': False, 'updating': True,
                      'preloading': False, 'pending_callback': False, 'client_inactive': False,
                      'client_gui': False, 'client_gui_owner': False, 'player_ready': True,
                      'video_provenance_known': True, 'contains_video': False, 'crossed_blocked_update': False}
            counts = dict.fromkeys(performance._RENDER_SOURCE_COUNTS, 0)
            counts.update(started=4, finished=4, accepted=4, commands=4, deviceful=4,
                          world_draws=1, present_commands=1)
            frame['source_render_witness'] = {
                'schema': 1, 'epoch': 1, 'frame_id': fid, 'interval_occurrence': fid,
                'swap_occurrence': fid, 'owner': dict(owner), 'known': True, 'complete': True,
                'sealed': True, 'issues': 0, 'part_index': 1, 'part_count': 2, 'observed_parts': 2,
                'sdk_caller': 0x82241DA8, 'frontbuffer': 0x100000, 'counts': counts, 'semantic_safety': safety,
                'semantic_identity_first': 0, 'semantic_identity_last': 0, 'semantic_identity_exhausted': False}
            def resource(allocation, key, fmt):
                return {'allocation': allocation, 'key': key, 'version': fid,
                        'width': 3440, 'height': 1440, 'format': fmt}
            frame['render_lineage'] = {
                'schema': 1, 'enabled': True, 'sealed': True, 'complete': True,
                'epoch': 1, 'frame_id': fid, 'interval_occurrence': fid, 'swap_occurrence': fid,
                'owner': dict(owner), 'reasons': 0,
                'counts': {'color_clears': 1, 'color_draws': 1, 'resolves': 1, 'presents': 1},
                'source_color_clears': 1, 'source_color_draws': 1,
                'source': resource(10, 0x3000, 115),
                'resolved': resource(20, 0x100000 << 32 | 0x400000, 90),
                'target': resource(30, 0, 90), 'present_object': 0x100000,
                'present_storage': 0x400000, 'present_format': 54}
            frame['render_swap_receipts_dropped'] = 0
            cls.frames.append(frame)
            cls.gpus.append({'type': 'gpu', 'frame_id': fid, 'gpu_ms': 1.5,
                             'integrity_schema': 1, 'integrity_epoch': 1,
                             'gpu_success': True, 'encode_integrity': frame['encode_integrity']})
            cls.bodies.append({'type': 'render_swap_receipt', 'schema': 1, 'epoch': 1,
                'frame_id': fid, 'interval_occurrence': fid, 'swap_occurrence': fid,
                'owner': dict(owner), 'sdk_caller': 0x82241DA8, 'frontbuffer': 0x100000,
                'terminal_issues': 0, 'issues': 0, 'complete': True, 'tail_published': True,
                'normal_return': True, 'return_known': True, 'vd_swap_count': 1,
                'vd_swap_caller': 0x828678D8, 'vd_swap_device': owner['device'],
                'vd_swap_frontbuffer': 0x100000, 'raw_return_r3': 0xffffffffffffffff})
        cls.run_metadata = {'type': 'run', 'platform': 'macos-arm64', 'render_width': 3440,
                   'render_height': 1440, 'render_frame_gate': 'original_sdk_render_v1',
                   'integrity_epoch': 1, 'frame_integrity_gate': 'source_encode_v1',
                   'display_precision': {'mode': 'original10', 'target_format': 90, 'calibrated_format': 90}}
        cls.status = {'type': 'render_witness_status', 'schema': 1, 'dropped_body_receipts': 0}

    def records(self, *, frames=None, gpus=None, bodies=None, run=None, status=None):
        return [self.run_metadata if run is None else run, *(self.frames if frames is None else frames),
                *(self.gpus if gpus is None else gpus), *(self.bodies if bodies is None else bodies),
                self.status if status is None else status]

    def report(self, **kwargs):
        return analyze(self.records(**kwargs), warmup_seconds=0, target_fps=120,
                       target_width=3440, require_original_display_precision=True,
                       render_frame_gate='original_sdk_render_v1')

    def changed(self, path, value, *, kind='frame'):
        from copy import deepcopy
        rows = list({'frame': self.frames, 'gpu': self.gpus, 'body': self.bodies}[kind])
        row = rows[3600] = deepcopy(rows[3600])
        for key in path[:-1]:
            row = row[key]
        row[path[-1]] = value
        return {dict(frame='frames', gpu='gpus', body='bodies')[kind]: rows}

    def test_separate_positive_metric_preserves_legacy_and_raw_records(self):
        result = self.report()
        self.assertTrue(result['steady_original_sdk_render_fps_1440p_verified'], result['reasons'])
        self.assertEqual(result['strict_errors'], [])
        self.assertEqual(result['average_unique_fps'], 120)
        self.assertEqual(result['minimum_rolling_1s']['fps'], 120)
        self.assertEqual(result['gpu']['timings']['count'], 7200)
        self.assertEqual(result['whole_capture_positive_render_frames'], 7201)
        old = analyze(self.records(), warmup_seconds=0, target_fps=120, target_width=3440,
                      require_original_display_precision=True)
        self.assertEqual(result['legacy_completed_update_report'], old)
        self.assertFalse(old['steady_target_fps_1440p_verified'])
        self.assertEqual(old['lifecycle_exclusion_counts']['update_not_fresh'], 7201)
        self.assertNotIn('steady_target_fps_1440p_verified', result)
        self.assertFalse(self.frames[3600]['gameplay'])
        self.assertTrue(self.frames[3600]['lifecycle_updating'])
        self.assertEqual(self.bodies[3600]['raw_return_r3'], 0xffffffffffffffff)

    def test_explicit_selection_and_declared_capability_are_both_required(self):
        for value in (None, 'guest_lifecycle_v2', True, 1):
            run = dict(self.run_metadata)
            if value is None: run.pop('render_frame_gate')
            else: run['render_frame_gate'] = value
            result = self.report(run=run)
            self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
            self.assertGreater(result['strict_error_count'], 0)
            self.assertEqual(result['average_unique_fps'], 120)
        for value in ('v1', False, 0, [], {}):
            with self.subTest(value=value), self.assertRaises(ValueError):
                analyze([], render_frame_gate=value)
        legacy = analyze(self.records(), warmup_seconds=0, target_fps=120, target_width=3440)
        self.assertNotIn('metric', legacy)
        # New capability/records never make an old capture pass the new gate.
        historical = [dict(self.run_metadata), *capture(fps=120, width=3440)]
        result = analyze(historical, warmup_seconds=0, target_fps=120, target_width=3440,
                         render_frame_gate='original_sdk_render_v1')
        self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
        self.assertEqual(result['average_unique_fps'], 120)

    def test_adversarial_source_lineage_and_body_cannot_qualify(self):
        faults = [
            ('frame', ('source_render_witness', 'owner', 'native_thread_id'), 999),
            ('frame', ('source_render_witness', 'observed_parts'), 1),
            ('frame', ('source_render_witness', 'counts', 'started'), 3),
            ('frame', ('source_render_witness', 'counts', 'unknown'), 1),
            ('frame', ('source_render_witness', 'counts', 'commands'), 0),
            ('frame', ('render_lineage', 'frame_id'), 2),
            ('frame', ('render_lineage', 'swap_occurrence'), 2),
            ('frame', ('render_lineage', 'owner', 'device'), 9),
            ('frame', ('render_lineage', 'resolved', 'key'), 1),
            ('frame', ('render_lineage', 'target', 'allocation'), 20),
            ('frame', ('render_lineage', 'target', 'width'), 2560),
            ('frame', ('render_lineage', 'source', 'key'), 0x999),
            ('frame', ('render_lineage', 'source', 'version'), 3601),
            ('frame', ('render_lineage', 'target', 'format'), 70),
            ('frame', ('render_lineage', 'reasons'), 32),
            ('frame', ('render_lineage', 'counts', 'resolves'), 0),
            ('frame', ('render_lineage', 'counts', 'presents'), 2),
            ('body', ('frame_id',), 2),
            ('body', ('owner', 'context'), 1),
            ('body', ('sdk_caller',), 0),
            ('body', ('vd_swap_count',), 0),
            ('body', ('vd_swap_caller',), 0),
            ('body', ('vd_swap_frontbuffer',), 0),
            ('body', ('normal_return',), False),
            ('body', ('return_known',), False),
            ('body', ('tail_published',), False),
        ]
        for kind, path, value in faults:
            with self.subTest(kind=kind, path=path):
                result = self.report(**self.changed(path, value, kind=kind))
                self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
                self.assertGreater(result['strict_error_count'], 0)
                self.assertAlmostEqual(result['average_unique_fps'], 120)
                self.assertEqual(result['unique_world_frames'], sum(
                    result['window_start_ns'] <= f['timestamp_ns'] < result['window_end_ns']
                    for f in self.frames))

    def test_unknown_and_valid_negative_evidence_are_retained_exclusions(self):
        from copy import deepcopy
        for fault in ('clear_only', 'depth_only', 'body_unknown', 'source_unknown', 'lineage_absent', 'source_absent'):
            frames, bodies = list(self.frames), list(self.bodies)
            row = frames[3600] = deepcopy(frames[3600])
            if fault in ('clear_only', 'depth_only'):
                l = row['render_lineage']
                l['source_color_draws'] = l['counts']['color_draws'] = 0
                if fault == 'depth_only':
                    l.update(complete=False, reasons=32, source_color_clears=0)
                    l['counts']['color_clears'] = 0
            elif fault == 'body_unknown':
                b = bodies[3600] = deepcopy(bodies[3600])
                b.update(complete=False, normal_return=False, return_known=False, issues=1 << 13)
            elif fault == 'source_unknown':
                row['source_render_witness'].update(known=False, complete=False, issues=1)
            else:
                row.pop('render_lineage' if fault == 'lineage_absent' else 'source_render_witness')
            result = self.report(frames=frames, bodies=bodies)
            self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
            self.assertEqual(result['strict_errors'], [], (fault, result['strict_errors']))
            self.assertEqual(result['unqualified_world_sample_count'], 1)
            self.assertEqual(result['average_unique_fps'], 120)

    def test_all_captured_semantic_safety_is_required_but_future_legacy_state_is_not(self):
        positives = ('known', 'identity_consistent', 'player_ready', 'video_provenance_known')
        negatives = ('preloading', 'pending_callback', 'client_inactive', 'client_gui',
                     'client_gui_owner', 'contains_video', 'crossed_blocked_update')
        for field in (*positives, *negatives, 'player'):
            value = 0 if field == 'player' else field not in positives
            result = self.report(**self.changed(('source_render_witness', 'semantic_safety', field), value))
            self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'], field)
            self.assertEqual(result['render_exclusion_counts'].get('semantic_safety'), 1)
            self.assertEqual(result['average_unique_fps'], 120)
        frames = list(self.frames)
        # These legacy observations may include later state. Only immutable
        # captured semantic safety belongs to the new render witness.
        frames[3600] = dict(frames[3600], lifecycle_preloading=True, lifecycle_known=False,
                            lifecycle_player_ready=False, lifecycle_client_gui=True)
        result = self.report(frames=frames)
        self.assertTrue(result['steady_original_sdk_render_fps_1440p_verified'], result['strict_errors'])
        self.assertFalse(result['legacy_completed_update_report']['steady_target_fps_1440p_verified'])

    def test_dedicated_owned_gpu_and_whole_capture_proofs_are_mandatory(self):
        for kind, path, value in (
                ('gpu', ('gpu_success',), False), ('gpu', ('integrity_epoch',), 2),
                ('gpu', ('gpu_ms',), 0), ('gpu', ('encode_integrity', 'counts', 'accepted'), 0),
                ('frame', ('source_integrity', 'complete'), False),
                ('frame', ('encode_integrity', 'reasons'), 1)):
            with self.subTest(kind=kind, path=path):
                result = self.report(**self.changed(path, value, kind=kind))
                self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
                self.assertEqual(result['whole_capture_owned_integrity_failures'], 1)
                self.assertEqual(result['average_unique_fps'], 120)
        # Clean inline evidence cannot replace the uniquely owned dedicated row.
        for rows in (self.gpus[:3600] + self.gpus[3601:], [*self.gpus, self.gpus[3600]]):
            result = self.report(gpus=rows)
            self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
            self.assertEqual(result['whole_capture_owned_integrity_failures'], 1)

    def test_native_ui_safety_is_independent_and_strict_without_legacy_reclassification(self):
        cases = (
            ({'gui_active': True, 'native_ui_safe': False}, False),
            ({'gui_active': False, 'native_ui_safe': False}, False),  # Native pointer/menu unsafe.
            ({}, False),  # Missing observation is unknown, never inferred.
            ({'native_ui_safe': None}, True),
            ({'native_ui_safe': 1}, True),
            ({'native_ui_safe': 'true'}, True),
            ({'gui_active': True, 'native_ui_safe': True}, True),
            ({'world': False, 'native_ui_safe': True}, True),
        )
        for changes, malformed in cases:
            with self.subTest(changes=changes):
                frames = list(self.frames)
                row = frames[3600] = dict(frames[3600], **changes)
                if not changes:
                    row.pop('native_ui_safe')
                result = self.report(frames=frames)
                self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
                self.assertEqual(bool(result['strict_error_count']), malformed)
                self.assertEqual(result['whole_capture_owned_integrity_failures'], 0)
                self.assertEqual(result['legacy_completed_update_report'], analyze(
                    self.records(frames=frames), warmup_seconds=0, target_fps=120, target_width=3440,
                    require_original_display_precision=True))
                # Retain every raw world timestamp, including the unsafe row.
                self.assertEqual(result['unique_world_frames'], 7199 if changes.get('world') is False else 7200)
                if changes.get('world') is not False:
                    self.assertEqual(result['average_unique_fps'], 120)

    def test_published_identity_changes_cannot_hide_an_a_to_b_to_a_transition(self):
        from copy import deepcopy
        for exhausted, changed, consistent, malformed in (
                (False, True, False, False), (False, True, True, True),
                (True, False, False, False), (True, False, True, True)):
            with self.subTest(exhausted=exhausted, changed=changed, consistent=consistent):
                frames = list(self.frames)
                row = frames[3600] = deepcopy(frames[3600])
                s = row['source_render_witness']
                s.update(semantic_identity_first=5, semantic_identity_last=7 if changed else 5,
                         semantic_identity_exhausted=exhausted)
                # Application/client/player return to their identical original
                # scalar values. The monotonic generation is the witness.
                s['semantic_safety']['identity_consistent'] = consistent
                result = self.report(frames=frames)
                self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
                self.assertEqual(bool(result['strict_error_count']), malformed)
                self.assertEqual(result['average_unique_fps'], 120)
        result = self.report(**self.changed(('source_render_witness', 'semantic_identity_last'), True))
        self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
        self.assertGreater(result['strict_error_count'], 0)

    def test_inline_gpu_associations_cannot_be_repaired_by_clean_dedicated_rows(self):
        for path, value in ((('completed_gpu_frame',), 2),
                            (('completed_integrity', 'epoch'), 2),
                            (('completed_integrity', 'counts', 'accepted'), 0),
                            (('gpu_ms',), 99), (('gpu_success',), False)):
            with self.subTest(path=path):
                result = self.report(**self.changed(path, value))
                self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
                self.assertEqual(result['whole_capture_owned_integrity_failures'], 0)
                self.assertEqual(result['render_exclusion_counts'].get('inline_gpu_association'), 1)
                self.assertEqual(result['average_unique_fps'], 120)
        # Correctly associated delayed completion remains valid.
        frames = list(self.frames)
        frames[3600] = dict(frames[3600], completed_gpu_frame=self.frames[3599]['frame_id'],
                            completed_integrity=self.frames[3599]['encode_integrity'])
        result = self.report(frames=frames)
        self.assertTrue(result['steady_original_sdk_render_fps_1440p_verified'], result['strict_errors'])

    def test_duplicate_sdk_event_drops_and_strict_types_fail_without_trimming(self):
        result = self.report(bodies=[*self.bodies, self.bodies[3600]])
        self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
        self.assertTrue(any('Duplicate SDK swap' in e for e in result['strict_errors']))
        for path, value, kind in (
                (('source_render_witness', 'schema'), True, 'frame'),
                (('source_render_witness', 'sealed'), 1, 'frame'),
                (('source_render_witness', 'owner', 'device'), 1 << 32, 'frame'),
                (('render_lineage', 'source', 'version'), -1, 'frame'),
                (('render_lineage', 'counts', 'presents'), True, 'frame'),
                (('raw_return_r3',), 1 << 64, 'body'),
                (('normal_return',), 1, 'body'),
                (('render_swap_receipts_dropped',), 1, 'frame')):
            with self.subTest(path=path, value=value):
                result = self.report(**self.changed(path, value, kind=kind))
                self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
                self.assertGreater(result['strict_error_count'], 0)
                self.assertEqual(result['average_unique_fps'], 120)
        for status in (dict(self.status, dropped_body_receipts=1), dict(self.status, schema=2)):
            self.assertFalse(self.report(status=status)['steady_original_sdk_render_fps_1440p_verified'])

    def test_safe_empty_fallback_and_video_counts_match_actual_source_protocol(self):
        frames = list(self.frames)
        from copy import deepcopy
        row = frames[3600] = deepcopy(frames[3600])
        row['source_integrity']['counts'].update(attempted=6, accepted=5, fallback=1, safe_empty=1)
        row['source_render_witness']['counts'].update(started=6, finished=6, accepted=5,
                                                     safe_empty=1, deviceful=5, device_independent=1)
        result = self.report(frames=frames)
        self.assertTrue(result['steady_original_sdk_render_fps_1440p_verified'], result['strict_errors'])
        row = deepcopy(row)
        frames[3600] = row
        row['source_render_witness']['counts'].update(video_started=1, video_finished=1)
        row['source_render_witness']['semantic_safety']['contains_video'] = True
        result = self.report(frames=frames)
        self.assertEqual(result['strict_errors'], [])
        self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
        self.assertEqual(result['render_exclusion_counts']['semantic_safety'], 1)

    def test_unknown_boot_and_last_unreturned_body_remain_visible_outside_window(self):
        from copy import deepcopy
        boot = deepcopy(self.frames[0]); boot.update(frame_id=1, guest_frame_id=1, completed_gpu_frame=1,
                                                    timestamp_ns=0, world=False, native_ui_safe=False)
        for k in ('source_integrity', 'encode_integrity', 'completed_integrity'):
            boot[k]['frame_id'] = 1
        boot['source_render_witness'].update(frame_id=1, known=False, complete=False, issues=1,
                                            interval_occurrence=0, swap_occurrence=0, sdk_caller=0)
        boot['source_render_witness']['semantic_safety'].update(frame_id=1, known=False)
        boot['render_lineage'].update(frame_id=1, complete=False, reasons=32)
        gpu = dict(self.gpus[0], frame_id=1, encode_integrity=boot['encode_integrity'])
        last = deepcopy(self.bodies[-1])
        last.update(epoch=0, frame_id=0, swap_occurrence=99999, interval_occurrence=99999,
                    complete=False, tail_published=False, normal_return=False, return_known=False,
                    issues=(1 << 13) | (1 << 17))
        result = self.report(frames=[boot, *self.frames], gpus=[gpu, *self.gpus], bodies=[*self.bodies, last])
        self.assertTrue(result['steady_original_sdk_render_fps_1440p_verified'], result['strict_errors'])
        self.assertEqual(result['total_frame_records'], 7202)
        self.assertEqual(result['whole_capture_positive_render_frames'], 7201)
        self.assertGreater(result['whole_capture_render_exclusion_counts']['not_world'], 0)
        # Even outside the timing window, an actual source/GPU failure is fatal.
        gpu = dict(gpu, gpu_success=False)
        result = self.report(frames=[boot, *self.frames], gpus=[gpu, *self.gpus], bodies=[*self.bodies, last])
        self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
        self.assertEqual(result['whole_capture_owned_integrity_failures'], 1)

    def test_cli_explicit_metric_does_not_change_default_cli(self):
        output = io.StringIO()
        with patch.object(sys, 'argv', ['analyze_macos_performance.py', 'capture.jsonl',
                '--warmup-seconds', '0', '--target-fps', '120', '--target-width', '3440',
                '--require-original-display-precision', '--render-frame-gate', 'original_sdk_render_v1']), \
                patch.object(performance, 'load_records', return_value=self.records()), redirect_stdout(output):
            self.assertEqual(performance.main(), 0)
        result = json.loads(output.getvalue())
        self.assertEqual(result['metric'], 'original_sdk_render_v1')
        self.assertTrue(result['steady_original_sdk_render_fps_1440p_verified'], result['reasons'])


class OriginalSdkRenderV2MetricTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        from copy import deepcopy
        OriginalSdkRenderMetricTests.setUpClass.__func__(cls)
        cls.v1_frame = deepcopy(cls.frames[3600])
        cls.run_metadata = dict(cls.run_metadata, render_frame_gate='original_sdk_render_v2')
        for frame in cls.frames:
            l = frame['render_lineage']; fid = frame['frame_id']
            l['schema'] = 2
            # Native allocation initialization is history, never original work.
            l['source_color_clears'] = l['counts']['color_clears'] = 0
            l['definition'] = {'kind': 1, 'allocation': l['source']['allocation'], 'epoch': 1,
                'frame_id': 1, 'resource_version': 1, 'whole_defined': True, 'invalidation_reasons': 0}
            l['writer'] = {'epoch': 1, 'frame_id': fid, 'interval_occurrence': fid,
                'owner': deepcopy(l['owner']), 'resource_version': l['source']['version'],
                'accepted_color_draws': 1, 'color_write_mask': 14}
            l['resolve'] = {'epoch': 1, 'frame_id': fid, 'interval_occurrence': fid,
                'encoded': True, 'full_copy': True, 'reasons': 0,
                'region': [0, 0, 3440, 1440], 'offset': [0, 0], 'face': 0, 'mip': 0}
            l['raw_parent'] = {key: deepcopy(l[key]) for key in
                ('source', 'definition', 'writer', 'resolve', 'source_color_clears', 'source_color_draws')}
        cls.zero_owner = dict.fromkeys(('native_thread_id', 'context', 'base', 'device'), 0)
        cls.zero_resource = dict.fromkeys(('allocation', 'key', 'version', 'width', 'height', 'format'), 0)
        cls.zero_definition = {'kind': 0, 'allocation': 0, 'epoch': 0, 'frame_id': 0,
            'resource_version': 0, 'whole_defined': False, 'invalidation_reasons': 0}
        cls.zero_writer = {'epoch': 0, 'frame_id': 0, 'interval_occurrence': 0,
            'owner': deepcopy(cls.zero_owner), 'resource_version': 0, 'accepted_color_draws': 0, 'color_write_mask': 0}
        cls.zero_resolve = {'epoch': 0, 'frame_id': 0, 'interval_occurrence': 0,
            'encoded': False, 'full_copy': False, 'reasons': 0,
            'region': [0, 0, 0, 0], 'offset': [0, 0], 'face': 0, 'mip': 0}
        # Actual successful owned native-clear GPU frame, with no source SDK
        # render/body/lineage positivity. It is the prior initialization owner.
        boot = deepcopy(cls.frames[0])
        boot.update(frame_id=1, guest_frame_id=1, timestamp_ns=0, world=False,
                    native_ui_safe=False, completed_gpu_frame=1)
        boot['source_integrity'] = proof(1)
        boot['source_integrity']['counts'].update(attempted=0, accepted=0)
        boot['encode_integrity'] = proof(1); boot['completed_integrity'] = proof(1)
        s = boot['source_render_witness']
        s.update(frame_id=1, interval_occurrence=0, swap_occurrence=0, owner=deepcopy(cls.zero_owner),
            known=False, complete=False, issues=1, part_index=0, part_count=1, observed_parts=1, sdk_caller=0, frontbuffer=0)
        s['counts'] = dict.fromkeys(performance._RENDER_SOURCE_COUNTS, 0)
        safety = s['semantic_safety']
        safety.update(frame_id=0, first_sequence=0, last_sequence=0, first_completed_sequence=0,
            completed_sequence=0, application=0, client=0, player=0, known=False, player_ready=False,
            update_fresh=False, updating=False)
        l = boot['render_lineage']
        l.update(frame_id=1, interval_occurrence=0, swap_occurrence=0, owner=deepcopy(cls.zero_owner),
                 complete=False, reasons=8, source_color_clears=0, source_color_draws=0)
        l['counts'] = dict.fromkeys(('color_clears', 'color_draws', 'resolves', 'presents'), 0)
        for key in ('source', 'resolved', 'target'): l[key] = deepcopy(cls.zero_resource)
        for key in ('definition', 'writer', 'resolve'): l[key] = deepcopy(getattr(cls, 'zero_' + key))
        l['raw_parent'] = {key: deepcopy(l[key]) for key in
            ('source', 'definition', 'writer', 'resolve', 'source_color_clears', 'source_color_draws')}
        cls.frames.insert(0, boot)
        cls.gpus.insert(0, {'type': 'gpu', 'frame_id': 1, 'gpu_ms': 1.5,
            'integrity_schema': 1, 'integrity_epoch': 1, 'gpu_success': True, 'encode_integrity': proof(1)})

    records = OriginalSdkRenderMetricTests.records
    changed = OriginalSdkRenderMetricTests.changed

    def report(self, **kwargs):
        return analyze(self.records(**kwargs), warmup_seconds=0, target_fps=120,
                       target_width=3440, require_original_display_precision=True,
                       render_frame_gate='original_sdk_render_v2')

    def test_prior_native_initialization_and_current_rgb_render_qualify_separately(self):
        result = self.report()
        self.assertTrue(result['steady_original_sdk_render_fps_1440p_verified'], result['strict_errors'])
        self.assertEqual(result['metric'], 'original_sdk_render_v2')
        self.assertEqual(result['strict_errors'], [])
        self.assertEqual(result['whole_capture_positive_render_frames'], 7201)
        self.assertEqual(result['average_unique_fps'], 120)
        self.assertEqual(result['gpu']['missing_or_invalid_owned_completion_count'], 0)
        self.assertFalse(result['legacy_completed_update_report']['steady_target_fps_1440p_verified'])
        self.assertEqual(result['legacy_completed_update_report'], analyze(
            self.records(), warmup_seconds=0, target_fps=120, target_width=3440,
            require_original_display_precision=True))
        self.assertFalse(self.frames[0]['source_render_witness']['complete'])
        self.assertFalse(self.frames[0]['render_lineage']['complete'])
        self.assertTrue(all(f['render_lineage']['source_color_clears'] == 0 for f in self.frames))

    def test_explicit_v2_selection_and_no_schema_mixing(self):
        from copy import deepcopy
        frames = list(self.frames); frames[3601] = deepcopy(self.v1_frame)
        result = self.report(frames=frames)
        self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
        self.assertGreater(result['strict_error_count'], 0)
        result = self.report(run=dict(self.run_metadata, render_frame_gate='original_sdk_render_v1'))
        self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
        old = analyze(self.records(), warmup_seconds=0, target_fps=120, target_width=3440,
                      render_frame_gate='original_sdk_render_v1')
        self.assertFalse(old['steady_original_sdk_render_fps_1440p_verified'])
        self.assertEqual(old['metric'], 'original_sdk_render_v1')
        self.assertEqual(result['average_unique_fps'], 120)

    def test_certified_history_writer_and_exact_copy_mutants_fail(self):
        from copy import deepcopy
        faults = (
            (('definition', 'allocation'), 99), (('definition', 'epoch'), 2),
            (('definition', 'frame_id'), 7203), (('definition', 'kind'), 0),
            (('definition', 'resource_version'), 3601),  # Equal init/current write cannot be a later draw.
            (('definition', 'invalidation_reasons'), 2),
            (('writer', 'frame_id'), 1), (('writer', 'interval_occurrence'), 1),
            (('writer', 'owner', 'context'), 1), (('writer', 'resource_version'), 1),
            (('writer', 'color_write_mask'), 1),  # Alpha-only never establishes current displayed RGB.
            (('writer', 'accepted_color_draws'), 0),
            (('resolve', 'frame_id'), 1), (('resolve', 'encoded'), False),
            (('resolve', 'region'), [0, 0, 1720, 1440]), (('resolve', 'offset'), [1, 0]),
            (('resolve', 'face'), 1), (('resolve', 'reasons'), 8),
        )
        for path, value in faults:
            with self.subTest(path=path):
                frames = list(self.frames); row = frames[3600] = deepcopy(frames[3600]); l = row['render_lineage']
                # Keep the diagnostic mirror consistent, so this tests actual
                # certified requirements rather than just mirror inequality.
                for root in (l, l['raw_parent']):
                    out = root
                    for key in path[:-1]: out = out[key]
                    out[path[-1]] = value
                result = self.report(frames=frames)
                self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
                self.assertGreater(result['strict_error_count'], 0)
                self.assertEqual(result['average_unique_fps'], 120)
                self.assertEqual(result['whole_capture_owned_integrity_failures'], 0)

    def test_initialization_requires_actual_same_epoch_successful_owned_gpu(self):
        for gpus in (self.gpus[1:], [dict(self.gpus[0], gpu_success=False), *self.gpus[1:]]):
            result = self.report(gpus=gpus)
            self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
            self.assertEqual(result['whole_capture_owned_integrity_failures'], 1)
            self.assertGreater(result['render_exclusion_counts'].get('initialization_gpu_missing_or_failed', 0), 0)
            self.assertEqual(result['average_unique_fps'], 120)

    def test_raw_failed_parent_is_typed_and_never_becomes_positive_proof(self):
        from copy import deepcopy
        frames = list(self.frames); row = frames[3600] = deepcopy(frames[3600]); l = row['render_lineage']
        l.update(complete=False, reasons=1 << 13, source_color_clears=0, source_color_draws=0)
        for key in ('definition', 'writer', 'resolve'): l[key] = deepcopy(getattr(self, 'zero_' + key))
        result = self.report(frames=frames)
        self.assertEqual(result['strict_errors'], [])
        self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
        self.assertEqual(result['unqualified_world_sample_count'], 1)
        self.assertEqual(result['average_unique_fps'], 120)
        # Even unused diagnostics must satisfy the exact wire types.
        l['raw_parent']['resolve']['region'][2] = True
        result = self.report(frames=frames)
        self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
        self.assertGreater(result['strict_error_count'], 0)

    def test_unchanged_source_sdk_native_ui_and_full_gpu_requirements_still_apply(self):
        for kind, path, value in (
                ('frame', ('native_ui_safe',), False),
                ('frame', ('source_render_witness', 'semantic_safety', 'preloading'), True),
                ('frame', ('source_render_witness', 'owner', 'device'), 9),
                ('body', ('normal_return',), False),
                ('gpu', ('gpu_success',), False)):
            with self.subTest(kind=kind, path=path):
                result = self.report(**self.changed(path, value, kind=kind))
                self.assertFalse(result['steady_original_sdk_render_fps_1440p_verified'])
                self.assertEqual(result['average_unique_fps'], 120)
        output = io.StringIO()
        with patch.object(sys, 'argv', ['analyze_macos_performance.py', 'capture.jsonl',
                '--warmup-seconds', '0', '--target-fps', '120', '--target-width', '3440',
                '--require-original-display-precision', '--render-frame-gate', 'original_sdk_render_v2']), \
                patch.object(performance, 'load_records', return_value=self.records()), redirect_stdout(output):
            self.assertEqual(performance.main(), 0)
        result = json.loads(output.getvalue())
        self.assertTrue(result['steady_original_sdk_render_fps_1440p_verified'], result['strict_errors'])
        self.assertEqual(result['metric'], 'original_sdk_render_v2')


if __name__ == '__main__':
    unittest.main()
