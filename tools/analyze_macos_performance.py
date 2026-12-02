"""Measure unique native 1440p frames from buffered macOS benchmark JSONL.

Qualification requires at least 60 seconds of world frames after warmup,
the explicitly targeted native width at 1440 pixels high throughout, and the
requested average/rolling frame rate. The default width remains 2560 pixels.
The p99 interval limit is the nominal period rounded up to one timestamp
nanosecond; the default 300-FPS target retains its legacy 3.334-ms limit.
Missing, repeated, or out-of-order frame evidence and incomplete GPU completion
evidence prevent qualification. Short captures still produce measurements.
Original 10-bit display precision is required only when explicitly requested;
historical captures retain their existing default qualification rules.
"""
from __future__ import annotations

import argparse
import bisect
from collections import Counter
import json
import math
from pathlib import Path
import re
import statistics
import sys
from typing import Any, Iterable

SECOND = 1_000_000_000
TARGET_FPS = 300
TARGET_WIDTH = 2560
TARGET_HEIGHT = 1440


def percentile(values: list[float], fraction: float) -> float | None:
    if not values:
        return None
    ordered = sorted(values)
    index = fraction * (len(ordered) - 1)
    lower = math.floor(index)
    return ordered[lower] + (ordered[math.ceil(index)] - ordered[lower]) * (index - lower)


def distribution(values: list[float]) -> dict[str, Any]:
    return {'count': len(values), 'mean_ms': statistics.fmean(values) if values else None,
            'p50_ms': percentile(values, .50), 'p95_ms': percentile(values, .95),
            'p99_ms': percentile(values, .99), 'max_ms': max(values) if values else None}


def finite_nonnegative(value: Any) -> float | None:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    return float(value) if math.isfinite(value) and value >= 0 else None


def integer(value: Any, name: str) -> int:
    if isinstance(value, bool) or not isinstance(value, int) or value < 0:
        raise ValueError(f'{name} must be a nonnegative integer')
    return value


def positive_finite_target_fps(value: Any) -> float:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ValueError('target FPS must be finite and positive')
    try:
        value = float(value)
    except OverflowError as error:
        raise ValueError('target FPS must be finite and positive') from error
    if not math.isfinite(value) or value <= 0:
        raise ValueError('target FPS must be finite and positive')
    if not math.isfinite(1000 / value):
        raise ValueError('target FPS must have a finite representable interval budget')
    return value


def positive_target_width(value: Any) -> int:
    if type(value) is not int or value <= 0:
        raise ValueError('target width must be a positive integer')
    return value


def build_optimization_issue(value: Any) -> str | None:
    """Validate the optional build provenance without inferring missing fields."""
    if (not isinstance(value, dict)
            or set(value) != {'pgo_mode', 'profile_sha256', 'instrumented'}):
        return 'Run build_optimization metadata must contain pgo_mode, profile_sha256 and instrumented.'
    mode, profile, instrumented = (value[key] for key in ('pgo_mode', 'profile_sha256', 'instrumented'))
    if mode not in ('OFF', 'GENERATE', 'USE'):
        return 'Run build_optimization pgo_mode must be OFF, GENERATE or USE.'
    if type(instrumented) is not bool:
        return 'Run build_optimization instrumented must be a boolean.'
    digest = isinstance(profile, str) and re.fullmatch(r'[0-9a-f]{64}', profile) is not None
    if mode == 'USE':
        if not digest or instrumented:
            return 'Run build_optimization USE requires a lowercase SHA-256 profile and instrumented=false.'
    elif profile != 'none' or instrumented is not (mode == 'GENERATE'):
        return f'Run build_optimization {mode} requires profile_sha256=none and instrumented={str(mode == "GENERATE").lower()}.'
    if mode == 'GENERATE':
        return 'PGO GENERATE captures are instrumented diagnostics and cannot qualify.'
    return None


def display_precision_issue(value: Any) -> str | None:
    """Check actual Metal attachment provenance, not a requested policy flag."""
    if (not isinstance(value, dict)
            or set(value) != {'mode', 'target_format', 'calibrated_format'}):
        return 'Run display_precision metadata must contain mode, target_format and calibrated_format.'
    mode = value['mode']
    if mode not in ('original10', 'compatibility8'):
        return 'Run display_precision mode must be original10 or compatibility8.'
    expected = 90 if mode == 'original10' else 70
    if any(type(value[key]) is not int or value[key] != expected
           for key in ('target_format', 'calibrated_format')):
        return f'Run display_precision {mode} requires integer target_format={expected} and calibrated_format={expected}.'
    return None


def minimum_rolling_fps(times: list[int], start: int, end: int) -> dict[str, Any]:
    """Count unique arrivals in (t - one second, t], including worst gaps."""
    if end - start < SECOND:
        return {'fps': None, 'window_end_ns': None, 'windows_checked': 0}
    earliest = start + SECOND
    endpoints = {earliest, end}
    for timestamp in times:
        for candidate in (timestamp, timestamp - 1, timestamp + SECOND):
            if earliest <= candidate <= end:
                endpoints.add(candidate)
    lowest = None
    worst_end = None
    for endpoint in sorted(endpoints):
        count = bisect.bisect_right(times, endpoint) - bisect.bisect_right(times, endpoint - SECOND)
        if lowest is None or count < lowest:
            lowest, worst_end = count, endpoint
    return {'fps': lowest, 'window_end_ns': worst_end, 'windows_checked': len(endpoints)}


def load_records(path: Path) -> list[dict[str, Any]]:
    records = []
    with path.open(encoding='utf-8') as stream:
        for line_number, line in enumerate(stream, 1):
            if not line.strip():
                continue
            try:
                value = json.loads(line)
                if not isinstance(value, dict):
                    raise ValueError('record must be a JSON object')
            except (ValueError, json.JSONDecodeError) as error:
                raise ValueError(f'{path}:{line_number}: {error}') from error
            records.append(value)
    return records


def metadata_mismatches(records: list[dict[str, Any]], runs: list[dict[str, Any]],
                        target_width: int = TARGET_WIDTH, *,
                        require_original_display_precision: bool = False) -> list[str]:
    """Reject contradictory capture provenance without requiring new fields."""
    issues = set()
    identities = {'source', 'source_sha256', 'source_revision', 'source_commit',
                  'source_fingerprint', 'executable_sha256', 'native_inputs_fingerprint',
                  'build_id', 'build_fingerprint', 'git_revision', 'integrity_epoch',
                  'build_optimization', 'display_precision'}
    expected: dict[str, Any] = {}
    optimization_present = ['build_optimization' in run for run in runs]
    if any(optimization_present) and not all(optimization_present):
        issues.add('Run metadata mixes present and absent build_optimization provenance.')
    precision_present = ['display_precision' in run for run in runs]
    if any(precision_present) and not all(precision_present):
        issues.add('Run metadata mixes present and absent display_precision provenance.')
    if require_original_display_precision and (not runs or not all(precision_present)):
        issues.add('Original display precision requires run display_precision provenance with original10 and formats 90/90.')
    for run in runs:
        if 'engine_profile' in run:
            if type(run['engine_profile']) is not bool:
                issues.add('Run engine_profile must be a boolean.')
            elif run['engine_profile']:
                issues.add('Run engine_profile=true is diagnostic and cannot qualify.')
        if 'experiments' in run:
            experiments = run['experiments']
            if not isinstance(experiments, dict):
                issues.add('Run experiments metadata must be an object.')
            else:
                for name in ('gpu_profiling_requested', 'trace_present_formats_requested',
                             'thread_runtime_diagnostics_requested', 'command_timeline_requested',
                             'world_snapshot_cpu_requested', 'guest_thread_dispatch_trace_requested',
                             'main_world_cpu_requested', 'missing_texture_trace_requested'):
                    if name not in experiments:
                        continue
                    if type(experiments[name]) is not bool:
                        issues.add(f'Run experiments.{name} must be a boolean.')
                    elif experiments[name]:
                        issues.add(f'Run experiments.{name}=true is diagnostic and cannot qualify.')
        if 'build_optimization' in run:
            if issue := build_optimization_issue(run['build_optimization']):
                issues.add(issue)
        if 'display_precision' in run:
            if issue := display_precision_issue(run['display_precision']):
                issues.add(issue)
            elif require_original_display_precision and run['display_precision']['mode'] != 'original10':
                issues.add('Original display precision requires original10 with target_format=90 and calibrated_format=90.')
        if 'integrity_epoch' in run and (type(run['integrity_epoch']) is not int or run['integrity_epoch'] <= 0):
            issues.add('Run integrity_epoch is not a positive integer.')
        if 'frame_integrity_gate' in run and run['frame_integrity_gate'] != 'source_encode_v1':
            issues.add('Run frame integrity gate is unsupported.')
        for key in identities:
            if key in run:
                if key in expected and expected[key] != run[key]:
                    issues.add(f'Run metadata disagrees on {key}.')
                expected.setdefault(key, run[key])
        if 'platform' in run and run['platform'] != 'macos-arm64':
            issues.add('Run platform metadata is not macos-arm64.')
        if 'render_width' in run and run['render_width'] != target_width:
            issues.add(f'Run render_width metadata is not {target_width}.')
        if 'render_height' in run and run['render_height'] != TARGET_HEIGHT:
            issues.add('Run render_height metadata is not 1440.')
        if 'scale' in run:
            scale = run['scale']
            if isinstance(scale, bool) or not isinstance(scale, int) or scale <= 0:
                issues.add('Run scale metadata is not a positive integer.')
            else:
                for guest, rendered in (('guest_width', 'render_width'), ('guest_height', 'render_height')):
                    if guest in run and rendered in run and run[guest] * scale != run[rendered]:
                        issues.add(f'Run {guest}, scale and {rendered} metadata disagree.')
    for record in records:
        if record.get('type') not in ('frame', 'gpu'):
            continue
        if 'display_precision' in record:
            if issue := display_precision_issue(record['display_precision']):
                issues.add(f'{record["type"]} {issue}')
            if not any(precision_present):
                issues.add(f'{record["type"]} display_precision provenance has no matching run metadata.')
        for key, value in expected.items():
            if key in record and record[key] != value:
                issues.add(f'{record["type"]} source metadata disagrees with run {key}.')
        if 'platform' in record and record['platform'] != 'macos-arm64':
            issues.add(f'{record["type"]} platform metadata is not macos-arm64.')
    return sorted(issues)


def complete_integrity_proof(value: Any, frame_id: int) -> tuple | None:
    """Independently check the owned proof; do not trust its complete flag alone."""
    if not isinstance(value, dict):
        return None
    def uint(v: Any) -> bool:
        return isinstance(v, int) and not isinstance(v, bool) and 0 <= v <= 0xffffffffffffffff
    counts = value.get('counts')
    names = ('attempted', 'accepted', 'safe_empty', 'fallback', 'rejected', 'unknown', 'outstanding')
    if (not isinstance(counts, dict) or not all(uint(counts.get(k)) for k in names)
            or not uint(value.get('epoch')) or not value['epoch']
            or value.get('frame_id') != frame_id or not uint(value.get('frame_id'))
            or value.get('known') is not True or value.get('sealed') is not True
            or value.get('cancelled') is not False or value.get('complete') is not True
            or value.get('reasons') != 0 or not uint(value.get('reasons'))):
        return None
    if (counts['attempted'] != sum(counts[k] for k in ('accepted', 'safe_empty', 'rejected', 'unknown', 'outstanding'))
            or counts['fallback'] > counts['accepted']
            or any(counts[k] for k in ('rejected', 'unknown', 'outstanding'))):
        return None
    return (value['epoch'], frame_id, tuple(counts[k] for k in names))


def _analyze_legacy_v2(records: Iterable[dict[str, Any]], *, warmup_seconds: float = 10,
            duration_seconds: float = 60, target_fps: float = TARGET_FPS,
            target_width: int = TARGET_WIDTH,
            require_original_display_precision: bool = False) -> dict[str, Any]:
    target_fps = positive_finite_target_fps(target_fps)
    target_width = positive_target_width(target_width)
    if type(require_original_display_precision) is not bool:
        raise ValueError('require_original_display_precision must be a boolean')
    target_label = f'{target_fps:.15g}'
    budget = 1000 / target_fps
    period_ns = SECOND / target_fps
    # Integer-nanosecond captures alternate floor/ceil intervals at rates such
    # as 144 FPS. Allow that quantization only, keeping the old 300 contract.
    if target_fps == 300:
        p99_limit = 3.334
    elif math.isfinite(period_ns):
        p99_limit = math.ceil(period_ns) / 1_000_000
    else:
        p99_limit = budget  # At this magnitude a nanosecond is unrepresentable.
    if not math.isfinite(warmup_seconds) or warmup_seconds < 0:
        raise ValueError('warmup seconds must be finite and nonnegative')
    if not math.isfinite(duration_seconds) or duration_seconds <= 0:
        raise ValueError('duration seconds must be finite and positive')
    records = list(records)
    run_metadata = [item for item in records if item.get('type') == 'run']
    source_issues = metadata_mismatches(records, run_metadata, target_width,
        require_original_display_precision=require_original_display_precision)
    dropped_gpu = max((integer(item['gpu_completion_records_dropped'], 'gpu_completion_records_dropped')
                       for item in records if 'gpu_completion_records_dropped' in item), default=0)
    frames: list[dict[str, Any]] = []
    gpu: dict[int, float] = {}
    gpu_integrity: dict[int, tuple] = {}
    gpu_integrity_bad: set[int] = set()
    gpu_conflicts = 0
    gpu_lag: list[float] = []
    duplicate_ids: Counter[int] = Counter()
    seen_ids = set()
    out_of_order = 0
    previous_timestamp = -1
    previous_id = -1
    for item in records:
        kind = item.get('type')
        if kind == 'gpu':
            completed = integer(item.get('frame_id'), 'GPU frame_id')
            duration = finite_nonnegative(item.get('gpu_ms'))
        elif kind == 'frame':
            frame_id = integer(item.get('frame_id'), 'frame_id')
            timestamp = integer(item.get('timestamp_ns'), 'timestamp_ns')
            if frame_id in seen_ids:
                duplicate_ids[frame_id] += 1
            else:
                if timestamp <= previous_timestamp or frame_id <= previous_id:
                    out_of_order += 1
                seen_ids.add(frame_id)
                previous_timestamp, previous_id = timestamp, frame_id
                frames.append(item)
            completed = item.get('completed_gpu_frame')
            if completed is not None:
                completed = integer(completed, 'completed_gpu_frame')
            duration = finite_nonnegative(item.get('gpu_ms'))
            if completed is not None and duration is not None and duration > 0:
                gpu_lag.append(float(max(0, frame_id - completed)))
        else:
            continue
        if completed is not None and duration is not None and duration > 0:
            if completed in gpu and not math.isclose(gpu[completed], duration, rel_tol=1e-6, abs_tol=1e-6):
                gpu_conflicts += 1
            gpu[completed] = duration
        if completed and type(item.get('integrity_schema')) is int and item.get('integrity_schema') == 1:
            raw = item.get('encode_integrity') if kind == 'gpu' else item.get('completed_integrity')
            proof = complete_integrity_proof(raw, completed)
            if (item.get('gpu_success') is not True or proof is None
                    or type(item.get('integrity_epoch')) is not int or proof[0] != item.get('integrity_epoch')):
                gpu_integrity_bad.add(completed)
            elif completed in gpu_integrity and gpu_integrity[completed] != proof:
                gpu_integrity_bad.add(completed)
            else:
                gpu_integrity[completed] = proof

    # Preserve anomaly counts while sorting for meaningful descriptive output.
    frames.sort(key=lambda item: (item['timestamp_ns'], item['frame_id']))
    world_frames = [item for item in frames if item.get('world') is True]
    lifecycle_progress = {}
    previous_sequence = 0
    for item in frames:
        first, last = item.get('lifecycle_first_sequence'), item.get('lifecycle_sequence')
        completed = item.get('lifecycle_completed_sequence')
        valid = (isinstance(first, int) and not isinstance(first, bool) and first > 0
                 and isinstance(last, int) and not isinstance(last, bool) and last >= first
                 and isinstance(completed, int) and not isinstance(completed, bool)
                 and completed == last and completed > previous_sequence)
        lifecycle_progress[item['frame_id']] = valid
        if isinstance(completed, int) and not isinstance(completed, bool):
            previous_sequence = max(previous_sequence, completed)
    # World meshes also render menus, movies and loading screens. Only owned
    # engine-lifecycle evidence associated with this exact guest frame can
    # qualify; an operator's scenario label cannot supply missing evidence.
    def lifecycle_gameplay(item: dict[str, Any]) -> bool:
        positive = ('lifecycle_known', 'lifecycle_identity_consistent', 'lifecycle_update_fresh',
                    'lifecycle_player_ready', 'video_provenance_known')
        negative = ('lifecycle_updating', 'lifecycle_preloading', 'lifecycle_pending_callback',
                    'lifecycle_client_inactive', 'lifecycle_client_gui', 'lifecycle_client_gui_owner',
                    'lifecycle_crossed_blocked_update', 'video_active')
        first, last = item.get('lifecycle_first_sequence'), item.get('lifecycle_sequence')
        return (item.get('world') is True and item.get('gui_active') is False
                and item.get('lifecycle_eligible', item.get('gameplay')) is True and item.get('lifecycle_schema') == 2
                and item.get('guest_frame_id') == item.get('frame_id')
                and lifecycle_progress.get(item['frame_id'], False)
                and isinstance(first, int) and not isinstance(first, bool) and first > 0
                and isinstance(last, int) and not isinstance(last, bool) and last >= first
                and all(item.get(name) is True for name in positive)
                and all(item.get(name) is False for name in negative))
    def integrity(item: dict[str, Any]) -> bool:
        frame_id = item['frame_id']
        source = complete_integrity_proof(item.get('source_integrity'), frame_id)
        encoded = complete_integrity_proof(item.get('encode_integrity'), frame_id)
        return (type(item.get('integrity_schema')) is int and item.get('integrity_schema') == 1
                and type(item.get('integrity_epoch')) is int and source is not None and encoded is not None
                and source[0] == encoded[0] == item.get('integrity_epoch')
                and source[2][0] > 0 and encoded[2][0] > 0
                and frame_id not in gpu_integrity_bad and gpu_integrity.get(frame_id) == encoded)
    def gameplay(item: dict[str, Any]) -> bool:
        return lifecycle_gameplay(item) and item.get('gameplay') is True and integrity(item)
    # Keep historical raw-comparison warmup at the first verified lifecycle
    # state; missing new integrity evidence must not move it back to a menu.
    gameplay_frames = [item for item in world_frames if lifecycle_gameplay(item)]
    reasons = []
    target = {'fps': target_fps, 'render_width': target_width, 'render_height': TARGET_HEIGHT,
              'interval_budget_ms': budget, 'p99_limit_ms': p99_limit,
              'minimum_qualification_seconds': 60,
              'require_original_display_precision': require_original_display_precision,
              'required_display_precision': {'mode': 'original10', 'target_format': 90, 'calibrated_format': 90}
                  if require_original_display_precision else None}
    if not world_frames:
        return {'status': 'incomplete', 'steady_target_fps_1440p_verified': False,
                'steady_300fps_1440p_verified': False, 'target': target,
                'reasons': ['No world=true frame samples; startup, menus and repeated presents do not qualify.'],
                'metadata': run_metadata, 'total_frame_records': len(frames),
                'source_metadata_mismatches': source_issues,
                'gpu_completion_records_dropped': dropped_gpu,
                'duplicate_id_count': sum(duplicate_ids.values()), 'out_of_order_count': out_of_order}
    origin = (gameplay_frames or world_frames)[0]['timestamp_ns']
    start = origin + round(warmup_seconds * SECOND)
    requested_end = start + round(duration_seconds * SECOND)
    end = max(start, min(requested_end, frames[-1]['timestamp_ns']))
    observed_seconds = max(0, end - start) / SECOND
    complete = frames[-1]['timestamp_ns'] >= requested_end
    window = [item for item in frames if start <= item['timestamp_ns'] <= end]
    samples = [item for item in window if item.get('world') is True]
    counted = [item for item in samples if item['timestamp_ns'] < end]
    timestamps = [item['timestamp_ns'] for item in samples]
    intervals = [(right - left) / 1_000_000 for left, right in zip(timestamps, timestamps[1:])]
    slowest = sorted(intervals, reverse=True)[:max(1, math.ceil(len(intervals) * .01))]
    one_percent_low = 1000 / statistics.fmean(slowest) if slowest and statistics.fmean(slowest) > 0 else None
    dimensions = [item for item in samples
                  if item.get('render_width') != target_width or item.get('render_height') != TARGET_HEIGHT]
    ids = [item['frame_id'] for item in samples]
    missing_id_count = sum(max(0, right - left - 1) for left, right in zip(ids, ids[1:]))
    sample_ids = {item['frame_id'] for item in counted}
    window_ids = set(ids)
    window_duplicates = {frame: count for frame, count in duplicate_ids.items() if frame in window_ids}
    missing_gpu = sample_ids - gpu.keys()
    gpu_samples = [gpu[frame] for frame in sorted(sample_ids & gpu.keys())]
    rolling = minimum_rolling_fps(timestamps, start, end)
    interval_stats = distribution(intervals)
    average_fps = len(counted) / observed_seconds if observed_seconds > 0 else None
    over_budget = sum(value > budget for value in intervals)
    stages = {}
    for field in ('cpu_pump_ms', 'queue_wait_ms', 'cpu_render_ms', 'present_ms',
                  'gpu_wait_ms', 'drawable_wait_ms'):
        values = [value for item in counted if (value := finite_nonnegative(item.get(field))) is not None]
        stages[field] = distribution(values)
    if not complete:
        reasons.append(f'Capture contains {observed_seconds:.3f} of the requested {duration_seconds:.3f} seconds after warmup.')
    if duration_seconds < 60:
        reasons.append(f'A steady-{target_label} qualification requires at least 60 seconds of measurement.')
    if not counted or not intervals:
        reasons.append('Not enough unique world frames after warmup.')
    if dimensions:
        reasons.append(f'{len(dimensions)} world samples do not render at {target_width}x1440.')
    unqualified_world = sum(not gameplay(item) for item in samples)
    integrity_exclusions = {
        'missing_schema': sum(item.get('integrity_schema') != 1 for item in samples),
        'source_not_complete': sum(complete_integrity_proof(item.get('source_integrity'), item['frame_id']) is None for item in samples),
        'encode_not_complete': sum(complete_integrity_proof(item.get('encode_integrity'), item['frame_id']) is None for item in samples),
        'gpu_proof_missing': sum(item['frame_id'] not in gpu_integrity for item in samples),
        'gpu_proof_invalid_or_conflicting': sum(item['frame_id'] in gpu_integrity_bad for item in samples),
        'gpu_encode_mismatch': sum(
            complete_integrity_proof(item.get('encode_integrity'), item['frame_id']) is not None
            and gpu_integrity.get(item['frame_id']) != complete_integrity_proof(item.get('encode_integrity'), item['frame_id'])
            for item in samples),
        'identity_mismatch': sum(
            any(isinstance(item.get(key), dict) and
                (item[key].get('frame_id') != item['frame_id'] or item[key].get('epoch') != item.get('integrity_epoch'))
                for key in ('source_integrity', 'encode_integrity')) for item in samples),
        'zero_world_work': sum(
            any(isinstance(item.get(key), dict) and isinstance(item[key].get('counts'), dict)
                and item[key]['counts'].get('attempted') == 0 for key in ('source_integrity', 'encode_integrity'))
            for item in samples),
        'unqualified_frames': sum(not integrity(item) for item in samples),
    }
    lifecycle_exclusions = {
        'unknown': sum(item.get('lifecycle_schema') != 2 or item.get('lifecycle_known') is not True
                       for item in samples),
        'preloading': sum(item.get('lifecycle_preloading') is True for item in samples),
        'pending_callback': sum(item.get('lifecycle_pending_callback') is True for item in samples),
        'inactive': sum(item.get('lifecycle_client_inactive') is True for item in samples),
        'updating': sum(item.get('lifecycle_updating') is True for item in samples),
        'crossed_blocked_update': sum(item.get('lifecycle_crossed_blocked_update') is True for item in samples),
        'identity_changed': sum(item.get('lifecycle_identity_consistent') is not True for item in samples),
        'update_not_fresh': sum(item.get('lifecycle_update_fresh') is not True for item in samples),
        'sequence_not_fresh': sum(not lifecycle_progress.get(item['frame_id'], False) for item in samples),
        'gui': sum(item.get('lifecycle_client_gui') is True or item.get('lifecycle_client_gui_owner') is True
                   for item in samples),
        'player_unready': sum(item.get('lifecycle_player_ready') is not True for item in samples),
        'video': sum(item.get('video_active') is True for item in samples),
        'video_unknown': sum(item.get('video_provenance_known') is not True for item in samples),
        'frame_mismatch': sum(item.get('guest_frame_id') != item.get('frame_id') for item in samples),
    }
    if unqualified_world:
        reasons.append(f'{unqualified_world} world samples lack frame-owned lifecycle/integrity qualification; menus, loading, video, lost work and unknown states cannot qualify.')
    if integrity_exclusions['unqualified_frames']:
        reasons.append(f'{integrity_exclusions["unqualified_frames"]} world samples lack complete source/encode/matching-successful-GPU proof; historical captures remain raw comparisons only.')
    nonworld = len(window) - len(samples)
    if nonworld:
        reasons.append(f'{nonworld} non-world samples interrupt the measurement window.')
    if window_duplicates:
        reasons.append(f'{sum(window_duplicates.values())} duplicate frame IDs in the measurement window.')
    if missing_id_count:
        reasons.append(f'{missing_id_count} missing frame IDs in the measurement window.')
    if out_of_order:
        reasons.append(f'{out_of_order} frame IDs or timestamps are out of order in the capture.')
    if missing_gpu:
        reasons.append(f'{len(missing_gpu)} measured frames lack matching GPU completion/timing evidence.')
    if gpu_conflicts:
        reasons.append(f'{gpu_conflicts} GPU timing records disagree for the same completed frame.')
    if dropped_gpu:
        reasons.append(f'{dropped_gpu} GPU completion records were dropped; completion evidence is incomplete.')
    if source_issues:
        reasons.extend(source_issues)
    if average_fps is None or average_fps < target_fps:
        reasons.append(f'Average unique world-frame rate is below {target_label} FPS.')
    if rolling['fps'] is None or rolling['fps'] < target_fps:
        reasons.append(f'Minimum rolling one-second unique frame rate is below {target_label} FPS.')
    if interval_stats['p99_ms'] is None or interval_stats['p99_ms'] > p99_limit:
        reasons.append(f'99th-percentile world-frame interval exceeds {p99_limit:.15g} ms.')
    return {
        'status': 'complete' if complete else 'incomplete',
        'steady_target_fps_1440p_verified': not reasons,
        'steady_300fps_1440p_verified': target_fps == 300 and target_width == TARGET_WIDTH and not reasons,
        'target': target, 'reasons': reasons,
        'metadata': run_metadata, 'warmup_seconds': warmup_seconds,
        'source_metadata_mismatches': source_issues,
        'gpu_completion_records_dropped': dropped_gpu,
        'measurement_scope': 'gameplay' if samples and not unqualified_world else 'unqualified_world',
        'warmup_origin': 'first_ready_lifecycle' if gameplay_frames else 'first_world_unqualified',
        'unqualified_world_sample_count': unqualified_world,
        'lifecycle_exclusion_counts': lifecycle_exclusions,
        'integrity_exclusion_counts': integrity_exclusions,
        'requested_duration_seconds': duration_seconds, 'observed_duration_seconds': observed_seconds,
        'window_start_ns': start, 'window_end_ns': end, 'unique_world_frames': len(counted),
        'average_unique_fps': average_fps, 'intervals': interval_stats,
        'one_percent_low_fps': one_percent_low, 'minimum_rolling_1s': rolling,
        'intervals_over_3_333ms': sum(value > 3.333 for value in intervals),
        'intervals_over_budget': over_budget,
        'percent_intervals_over_budget': 100 * over_budget / len(intervals) if intervals else None,
        'dimension_mismatch_count': len(dimensions),
        'observed_render_dimensions': sorted({(item.get('render_width'), item.get('render_height')) for item in samples}, key=str),
        'duplicate_id_count': sum(window_duplicates.values()), 'duplicate_ids': sorted(window_duplicates)[:32],
        'missing_id_count': missing_id_count, 'out_of_order_count': out_of_order,
        'nonworld_sample_count': nonworld, 'cpu_stages': stages,
        'gpu': {'timings': distribution(gpu_samples), 'expected_completed_frames': len(sample_ids),
                'missing_completion_count': len(missing_gpu), 'missing_completion_ids': sorted(missing_gpu)[:32],
                'conflicting_timing_count': gpu_conflicts,
                'observed_completion_lag_frames': {'p50': percentile(gpu_lag, .5), 'max': max(gpu_lag) if gpu_lag else None}},
    }


# This metric is deliberately separate from completed-update lifecycle v2.
# Selecting it never changes an input record or the legacy report.
ORIGINAL_RENDER_GATE = 'original_sdk_render_v1'
_RENDER_SOURCE_COUNTS = ('started', 'finished', 'accepted', 'safe_empty', 'rejected',
    'outcome_unknown', 'outstanding', 'commands', 'deviceful', 'device_independent',
    'unknown', 'mixed', 'late', 'video_started', 'video_finished', 'video_outstanding',
    'world_draws', 'present_commands')
_RENDER_SAFETY_UINT64 = ('frame_id', 'first_sequence', 'last_sequence',
    'first_completed_sequence', 'completed_sequence')
_RENDER_SAFETY_BOOL = ('known', 'identity_consistent', 'update_fresh', 'updating',
    'preloading', 'pending_callback', 'client_inactive', 'client_gui', 'client_gui_owner',
    'player_ready', 'video_provenance_known', 'contains_video', 'crossed_blocked_update')
_RENDER_SOURCE_KEYS = {'schema', 'epoch', 'frame_id', 'interval_occurrence', 'swap_occurrence',
    'owner', 'known', 'complete', 'sealed', 'issues', 'part_index', 'part_count',
    'observed_parts', 'sdk_caller', 'frontbuffer', 'counts', 'semantic_safety',
    'semantic_identity_first', 'semantic_identity_last', 'semantic_identity_exhausted'}
_RENDER_LINEAGE_KEYS = {'schema', 'enabled', 'sealed', 'complete', 'epoch', 'frame_id',
    'interval_occurrence', 'swap_occurrence', 'owner', 'reasons', 'counts',
    'source_color_clears', 'source_color_draws', 'source', 'resolved', 'target',
    'present_object', 'present_storage', 'present_format'}
_RENDER_BODY_KEYS = {'type', 'schema', 'epoch', 'frame_id', 'interval_occurrence',
    'swap_occurrence', 'owner', 'sdk_caller', 'frontbuffer', 'terminal_issues', 'issues',
    'complete', 'tail_published', 'normal_return', 'return_known', 'vd_swap_count',
    'vd_swap_caller', 'vd_swap_device', 'vd_swap_frontbuffer', 'raw_return_r3'}


def _render_uint(value: Any, name: str, bits: int = 64) -> int:
    if type(value) is not int or not 0 <= value < 1 << bits:
        raise ValueError(f'{name} must be a uint{bits}')
    return value


def _render_object(value: Any, keys: set[str], name: str) -> dict[str, Any]:
    if not isinstance(value, dict) or set(value) != keys:
        raise ValueError(f'{name} must contain exactly {", ".join(sorted(keys))}')
    return value


def _render_bool(value: Any, name: str) -> bool:
    if type(value) is not bool:
        raise ValueError(f'{name} must be a boolean')
    return value


def _render_owner(value: Any) -> tuple[int, ...]:
    value = _render_object(value, {'native_thread_id', 'context', 'base', 'device'}, 'owner')
    return tuple(_render_uint(value[k], f'owner.{k}', 32 if k == 'device' else 64)
                 for k in ('native_thread_id', 'context', 'base', 'device'))


def _render_resource(value: Any, name: str) -> bool:
    value = _render_object(value, {'allocation', 'key', 'version', 'width', 'height', 'format'}, name)
    for key, item in value.items():
        _render_uint(item, f'{name}.{key}', 32 if key in ('width', 'height', 'format') else 64)
    # Native output resource keys can be zero; allocation identities cannot.
    return all(value[k] for k in ('allocation', 'version', 'width', 'height', 'format'))


def _render_source(value: Any) -> bool:
    value = _render_object(value, _RENDER_SOURCE_KEYS, 'source_render_witness')
    if _render_uint(value['schema'], 'source schema', 32) != 1:
        raise ValueError('unsupported source render witness schema')
    owner = _render_owner(value['owner'])
    for key in ('epoch', 'frame_id', 'interval_occurrence', 'swap_occurrence', 'issues', 'sdk_caller'):
        _render_uint(value[key], f'source.{key}')
    for key in ('frontbuffer', 'part_index', 'part_count', 'observed_parts'):
        _render_uint(value[key], f'source.{key}', 32)
    for key in ('known', 'complete', 'sealed'):
        _render_bool(value[key], f'source.{key}')
    for key in ('semantic_identity_first', 'semantic_identity_last'):
        _render_uint(value[key], f'source.{key}')
    _render_bool(value['semantic_identity_exhausted'], 'source.semantic_identity_exhausted')
    if value['issues'] & ~((1 << 19) - 1):
        raise ValueError('source issues contain unsupported bits')
    c = _render_object(value['counts'], set(_RENDER_SOURCE_COUNTS), 'source counts')
    for key, item in c.items():
        _render_uint(item, f'source.counts.{key}')
    if (c['started'] != c['finished'] + c['outstanding']
            or c['finished'] != sum(c[k] for k in ('accepted', 'safe_empty', 'rejected', 'outcome_unknown'))
            or c['deviceful'] + c['device_independent'] != c['started']
            or c['world_draws'] > c['deviceful'] or c['present_commands'] > c['commands']
            or c['video_started'] != c['video_finished'] + c['video_outstanding']):
        raise ValueError('source count conservation failed')
    known = bool(value['epoch'] and value['frame_id'] and value['interval_occurrence']
                 and all(owner) and not value['issues']
                 and not any(c[k] for k in ('unknown', 'mixed', 'late')))
    complete = bool(known and value['sealed'] and value['part_count'] == value['part_index'] + 1
        and value['swap_occurrence'] and value['sdk_caller'] == 0x82241DA8 and value['frontbuffer']
        and c['started'] and c['started'] == c['finished'] and not c['outstanding']
        and not c['video_outstanding'] and not c['rejected'] and not c['outcome_unknown']
        and c['world_draws'] and c['present_commands'] == 1 and c['commands'])
    if value['known'] != known or value['complete'] != complete:
        raise ValueError('source known/complete flags contradict raw evidence')
    if value['complete'] and value['observed_parts'] != value['part_count']:
        raise ValueError('source receipt is missing or duplicates parts')
    if value['observed_parts'] and value['observed_parts'] != value['part_index'] + 1:
        # Invalid native receipts carry invalidOrder rather than claiming known.
        if value['known']:
            raise ValueError('known source part order contradicts observed parts')
    s = _render_object(value['semantic_safety'],
        {'schema', 'application', 'client', 'player', *_RENDER_SAFETY_UINT64, *_RENDER_SAFETY_BOOL},
        'semantic_safety')
    if _render_uint(s['schema'], 'semantic safety schema', 32) != 2:
        raise ValueError('unsupported semantic safety schema')
    for key in _RENDER_SAFETY_UINT64:
        _render_uint(s[key], f'semantic_safety.{key}')
    for key in ('application', 'client', 'player'):
        _render_uint(s[key], f'semantic_safety.{key}', 32)
    for key in _RENDER_SAFETY_BOOL:
        _render_bool(s[key], f'semantic_safety.{key}')
    if s['identity_consistent'] and (value['semantic_identity_first'] != value['semantic_identity_last']
                                      or value['semantic_identity_exhausted']):
        raise ValueError('captured identity consistency contradicts published identity-change generation')
    if s['frame_id'] and s['frame_id'] != value['frame_id']:
        raise ValueError('semantic safety belongs to a different source frame')
    if s['known'] and (not s['frame_id'] or s['frame_id'] != value['frame_id']
                       or not s['first_sequence'] or s['last_sequence'] < s['first_sequence']
                       or not s['application'] or not s['client']
                       or s['first_completed_sequence'] > s['completed_sequence']
                       or s['completed_sequence'] > s['last_sequence']):
        raise ValueError('known semantic safety contradicts raw identities/sequences')
    return complete


def _render_lineage(value: Any) -> bool:
    value = _render_object(value, _RENDER_LINEAGE_KEYS, 'render_lineage')
    if _render_uint(value['schema'], 'lineage schema', 32) != 1:
        raise ValueError('unsupported render lineage schema')
    owner = _render_owner(value['owner'])
    for key in ('epoch', 'frame_id', 'interval_occurrence', 'swap_occurrence', 'reasons',
                'source_color_clears', 'source_color_draws'):
        _render_uint(value[key], f'lineage.{key}')
    for key in ('enabled', 'sealed', 'complete'):
        _render_bool(value[key], f'lineage.{key}')
    for key in ('present_object', 'present_storage', 'present_format'):
        _render_uint(value[key], f'lineage.{key}', 32)
    if value['reasons'] & ~((1 << 12) - 1):
        raise ValueError('lineage reasons contain unsupported bits')
    c = _render_object(value['counts'], {'color_clears', 'color_draws', 'resolves', 'presents'}, 'lineage counts')
    for key, item in c.items():
        _render_uint(item, f'lineage.counts.{key}')
    resources = [_render_resource(value[k], k) for k in ('source', 'resolved', 'target')]
    expected = bool(value['enabled'] and not value['reasons'] and value['source_color_clears']
                    and c['presents'] == 1 and c['resolves'])
    if value['complete'] != expected:
        raise ValueError('lineage complete flag contradicts raw evidence')
    if value['complete']:
        if (not value['sealed'] or not value['epoch'] or not value['frame_id']
                or not value['interval_occurrence'] or not value['swap_occurrence'] or not all(owner)
                or not all(resources) or not value['present_object']
                or len({value[k]['allocation'] for k in ('source', 'resolved', 'target')}) != 3
                or value['source_color_clears'] > c['color_clears']
                or value['source_color_draws'] > c['color_draws']):
            raise ValueError('complete lineage contradicts resource/owner/count evidence')
        if (len({(value[k]['width'], value[k]['height']) for k in ('source', 'resolved', 'target')}) != 1
                or value['resolved']['key'] != (value['present_object'] << 32 | value['present_storage'])
                or value['resolved']['format'] != {54: 90, 6: 70, 26: 110, 23: 55}.get(value['present_format'])):
            raise ValueError('complete lineage contradicts full-copy extents/frontbuffer format or storage')
    return value['complete']


def _render_body(value: Any) -> bool:
    value = _render_object(value, _RENDER_BODY_KEYS, 'render_swap_receipt')
    if value['type'] != 'render_swap_receipt' or _render_uint(value['schema'], 'body schema', 32) != 1:
        raise ValueError('unsupported SDK body receipt schema')
    owner = _render_owner(value['owner'])
    for key in ('epoch', 'frame_id', 'interval_occurrence', 'swap_occurrence', 'sdk_caller',
                'terminal_issues', 'issues', 'vd_swap_caller', 'raw_return_r3'):
        _render_uint(value[key], f'body.{key}')
    for key in ('frontbuffer', 'vd_swap_count', 'vd_swap_device', 'vd_swap_frontbuffer'):
        _render_uint(value[key], f'body.{key}', 32)
    for key in ('complete', 'tail_published', 'normal_return', 'return_known'):
        _render_bool(value[key], f'body.{key}')
    if (value['issues'] | value['terminal_issues']) & ~((1 << 19) - 1):
        raise ValueError('body issues contain unsupported bits')
    complete = bool(value['epoch'] and value['frame_id'] and value['interval_occurrence']
        and value['swap_occurrence'] and all(owner) and value['sdk_caller'] == 0x82241DA8
        and value['frontbuffer'] and not value['terminal_issues'] and not value['issues']
        and value['tail_published'] and value['normal_return'] and value['return_known']
        and value['vd_swap_count'] == 1 and value['vd_swap_caller'] == 0x828678D8
        and value['vd_swap_device'] == owner[3] and value['vd_swap_frontbuffer'] == value['frontbuffer'])
    if value['complete'] != complete:
        raise ValueError('SDK body complete flag contradicts raw evidence')
    # raw_return_r3 is data, not a success status or HRESULT.
    return complete


def _semantic_render_safe(s: dict[str, Any]) -> bool:
    return (s['known'] and s['identity_consistent'] and s['first_sequence'] > 0
        and s['last_sequence'] >= s['first_sequence'] and s['application'] and s['client']
        and 0 < s['player'] <= 0x7fffffff and s['player_ready'] and s['video_provenance_known']
        and not any(s[k] for k in ('preloading', 'pending_callback', 'client_inactive',
            'client_gui', 'client_gui_owner', 'contains_video', 'crossed_blocked_update')))


def _analyze_original_render(records: list[dict[str, Any]], legacy: dict[str, Any], *,
        warmup_seconds: float, duration_seconds: float, target_fps: float, target_width: int,
        require_original_display_precision: bool) -> dict[str, Any]:
    errors: list[str] = []
    def error(message: str) -> None:
        errors.append(message)
    runs = [r for r in records if r.get('type') == 'run']
    if not runs or any(r.get('render_frame_gate') != ORIGINAL_RENDER_GATE for r in runs):
        error('Every run must explicitly declare render_frame_gate=original_sdk_render_v1.')
    statuses = [r for r in records if r.get('type') == 'render_witness_status']
    dropped = 0
    if len(statuses) != 1:
        error('Exactly one final render_witness_status record is required.')
    for status in statuses:
        try:
            _render_object(status, {'type', 'schema', 'dropped_body_receipts'}, 'render_witness_status')
            if _render_uint(status['schema'], 'status schema', 32) != 1:
                raise ValueError('unsupported render witness status schema')
            dropped = max(dropped, _render_uint(status['dropped_body_receipts'], 'dropped_body_receipts'))
            if records.index(status) != len(records) - 1:
                error('render_witness_status must be the final capture record.')
        except ValueError as exc:
            error(str(exc))
    frames: list[dict[str, Any]] = []
    seen: set[int] = set()
    dedicated: dict[int, list[dict[str, Any]]] = {}
    bodies: dict[tuple[int, int], list[dict[str, Any]]] = {}
    body_valid: dict[int, bool] = {}
    swap_ids: set[int] = set()
    for index, r in enumerate(records):
        kind = r.get('type')
        if kind == 'gpu':
            dedicated.setdefault(integer(r.get('frame_id'), 'GPU frame_id'), []).append(r)
        elif kind == 'frame':
            fid = integer(r.get('frame_id'), 'frame_id')
            if fid in seen:
                error(f'Duplicate frame {fid}.')
            else:
                frames.append(r); seen.add(fid)
        elif kind == 'render_swap_receipt':
            try:
                body_valid[id(r)] = _render_body(r)
                key = r['epoch'], r['frame_id']
                bodies.setdefault(key, []).append(r)
                if r['swap_occurrence']:
                    if r['swap_occurrence'] in swap_ids:
                        error(f'Duplicate SDK swap occurrence {r["swap_occurrence"]}.')
                    swap_ids.add(r['swap_occurrence'])
            except ValueError as exc:
                error(f'Body record {index}: {exc}')
    ordered = sorted(frames, key=lambda f: (f['timestamp_ns'], f['frame_id']))
    if ordered != frames:
        error('Frame records are out of timestamp/frame order.')
    if any(a['timestamp_ns'] >= b['timestamp_ns'] or a['frame_id'] >= b['frame_id']
           for a, b in zip(frames, frames[1:])):
        error('Frame timestamps or IDs are not strictly increasing.')
    eligible: dict[int, bool] = {}
    failures: dict[int, list[str]] = {}
    positive_swaps: set[int] = set()
    positive_intervals: set[int] = set()
    whole_integrity: dict[int, bool] = {}
    gpu_ms: dict[int, float] = {}
    allocation_properties: dict[int, tuple] = {}
    allocation_versions: dict[int, int] = {}
    for f in ordered:
        fid = f['frame_id']; bad: list[str] = []
        # Preserve the independent native UI/pointer predicate. Captured guest
        # semantic safety cannot certify native menu/pointer state.
        if 'native_ui_safe' not in f:
            bad.append('native_ui_unknown')
        elif type(f['native_ui_safe']) is not bool:
            error(f'Frame {fid}: native_ui_safe must be a boolean.')
            bad.append('native_ui_malformed')
        elif f['native_ui_safe']:
            if f.get('world') is not True or f.get('gui_active') is not False:
                error(f'Frame {fid}: native_ui_safe contradicts world/gui_active evidence.')
                bad.append('native_ui_malformed')
        else:
            bad.append('native_ui_unsafe')
        if f.get('gui_active') is not False:
            bad.append('native_gui_unsafe_or_unknown')
        source_proof = complete_integrity_proof(f.get('source_integrity'), fid)
        encode_proof = complete_integrity_proof(f.get('encode_integrity'), fid)
        gs = dedicated.get(fid, [])
        g = gs[0] if len(gs) == 1 else None
        gd = finite_nonnegative(g.get('gpu_ms')) if g else None
        gp = complete_integrity_proof(g.get('encode_integrity'), fid) if g else None
        intact = bool(type(f.get('integrity_schema')) is int and f['integrity_schema'] == 1
            and type(f.get('integrity_epoch')) is int and f['integrity_epoch'] > 0
            and source_proof and encode_proof and source_proof[0] == encode_proof[0] == f['integrity_epoch']
            and g and type(g.get('integrity_schema')) is int and g['integrity_schema'] == 1
            and type(g.get('integrity_epoch')) is int and g['integrity_epoch'] == f['integrity_epoch']
            and g.get('gpu_success') is True and gp == encode_proof and gd is not None and gd > 0)
        whole_integrity[fid] = intact
        if not intact:
            error(f'Frame {fid} lacks unique complete source/encode/dedicated-owned-GPU proof.')
            bad.append('owned_integrity')
        elif gd is not None:
            gpu_ms[fid] = gd
        # Inline completion may refer to an older frame. It must name that
        # exact dedicated receipt; neither the current frame nor a clean later
        # receipt can repair contradictory inline evidence.
        completed = f.get('completed_gpu_frame')
        if completed is not None:
            try:
                _render_uint(completed, 'completed_gpu_frame')
                if completed:
                    matches = dedicated.get(completed, [])
                    inline = complete_integrity_proof(f.get('completed_integrity'), completed)
                    timing = finite_nonnegative(f.get('gpu_ms'))
                    own = matches[0] if len(matches) == 1 else None
                    own_timing = finite_nonnegative(own.get('gpu_ms')) if own else None
                    if (completed > fid or not own or not inline or inline != complete_integrity_proof(own.get('encode_integrity'), completed)
                            or f.get('gpu_success') is not True or own.get('gpu_success') is not True
                            or type(f.get('integrity_epoch')) is not int or inline[0] != f['integrity_epoch']
                            or own.get('integrity_epoch') != f['integrity_epoch']
                            or timing is None or timing <= 0 or own_timing is None or own_timing <= 0
                            or not math.isclose(timing, own_timing, rel_tol=1e-6, abs_tol=1e-6)):
                        raise ValueError('inline GPU completion does not match its actual dedicated frame/epoch/proof/timing')
            except ValueError as exc:
                error(f'Frame {fid}: {exc}'); bad.append('inline_gpu_association')
        try:
            dropped = max(dropped, _render_uint(f.get('render_swap_receipts_dropped'), 'render_swap_receipts_dropped'))
        except ValueError as exc:
            error(f'Frame {fid}: {exc}')
        s, l = f.get('source_render_witness'), f.get('render_lineage')
        source_ok = lineage_ok = False
        if s is None:
            bad.append('source_unknown')
        else:
            try:
                source_ok = _render_source(s)
                if (s['epoch'] and s['epoch'] != f.get('integrity_epoch')) or (s['frame_id'] and s['frame_id'] != fid):
                    raise ValueError('source witness belongs to a different epoch/frame')
                if s['epoch'] and s['frame_id'] and isinstance(f.get('source_integrity'), dict):
                    c, p = s['counts'], f['source_integrity'].get('counts', {})
                    pairs = {'started': 'attempted', 'accepted': 'accepted', 'safe_empty': 'safe_empty',
                             'rejected': 'rejected', 'outcome_unknown': 'unknown', 'outstanding': 'outstanding'}
                    if any(c[a] != p.get(b) for a, b in pairs.items()):
                        raise ValueError('source render counts disagree with owned source integrity')
                if not source_ok: bad.append('source_incomplete')
                if not _semantic_render_safe(s['semantic_safety']): bad.append('semantic_safety')
                if (s['semantic_identity_first'] != s['semantic_identity_last']
                        or s['semantic_identity_exhausted']):
                    bad.append('semantic_identity_changed_or_exhausted')
            except ValueError as exc:
                error(f'Frame {fid}: {exc}'); bad.append('source_malformed'); source_ok = False
        if l is None:
            bad.append('lineage_unknown')
        else:
            try:
                lineage_ok = _render_lineage(l)
                for name in ('source', 'resolved', 'target'):
                    resource = l[name]
                    allocation = resource['allocation']
                    if not allocation:
                        continue
                    properties = tuple(resource[k] for k in ('key', 'width', 'height', 'format'))
                    if allocation in allocation_properties and allocation_properties[allocation] != properties:
                        raise ValueError('nonreused allocation identity changes resource key/shape/format')
                    allocation_properties.setdefault(allocation, properties)
                    if lineage_ok:
                        if allocation in allocation_versions and resource['version'] <= allocation_versions[allocation]:
                            raise ValueError('complete current-frame lineage replays a prior resource write version')
                        allocation_versions[allocation] = resource['version']
                if (l['epoch'] and l['epoch'] != f.get('integrity_epoch')) or (l['frame_id'] and l['frame_id'] != fid):
                    raise ValueError('lineage belongs to a different epoch/frame')
                if not lineage_ok: bad.append('lineage_incomplete')
                if lineage_ok and (l['target']['width'] != f.get('render_width')
                                   or l['target']['height'] != f.get('render_height')):
                    raise ValueError('complete lineage dimensions disagree with actual frame dimensions')
                if lineage_ok and any(isinstance(run.get('display_precision'), dict)
                        and l['target']['format'] != run['display_precision'].get('target_format') for run in runs):
                    raise ValueError('complete lineage target format disagrees with run display precision')
                if not l['source_color_clears'] or not l['source_color_draws']:
                    bad.append('current_color_world_work_missing')
            except ValueError as exc:
                error(f'Frame {fid}: {exc}'); bad.append('lineage_malformed'); lineage_ok = False
        frame_epoch = f.get('integrity_epoch')
        bs = bodies.get((frame_epoch, fid), []) if type(frame_epoch) is int else []
        body_ok = len(bs) == 1 and body_valid.get(id(bs[0]), False)
        if len(bs) > 1: error(f'Frame {fid} has multiple SDK body receipts.')
        if not body_ok: bad.append('sdk_body_missing_or_incomplete')
        if source_ok and lineage_ok:
            common = ('epoch', 'frame_id', 'interval_occurrence', 'swap_occurrence', 'owner')
            if any(s[k] != l[k] for k in common) or s['frontbuffer'] != l['present_object']:
                error(f'Frame {fid} source/lineage association mismatch.'); bad.append('association_mismatch')
            if source_proof and (not source_proof[2][0] or not encode_proof or not encode_proof[2][0]):
                bad.append('zero_owned_world_work')
            if body_ok:
                b = bs[0]
                if any(s[k] != b[k] for k in common) or any(s[k] != b[k] for k in ('sdk_caller', 'frontbuffer')):
                    error(f'Frame {fid} SDK receipt association mismatch.'); bad.append('association_mismatch')
            if s['swap_occurrence'] in positive_swaps or s['interval_occurrence'] in positive_intervals:
                error(f'Frame {fid} reuses a source interval/SDK swap across frames.'); bad.append('replayed_sdk_interval')
            positive_swaps.add(s['swap_occurrence']); positive_intervals.add(s['interval_occurrence'])
        if f.get('world') is not True: bad.append('not_world')
        eligible[fid] = not bad
        failures[fid] = bad
    frame_keys = {(f['integrity_epoch'], f['frame_id']) for f in ordered if type(f.get('integrity_epoch')) is int}
    for (epoch, fid), bs in bodies.items():
        if any(body_valid.get(id(b), False) for b in bs) and (epoch, fid) not in frame_keys:
            error(f'Complete SDK body receipt has no captured epoch/frame: {epoch}/{fid}.')
    for fid, gs in dedicated.items():
        if fid not in seen or len(gs) != 1:
            error(f'Dedicated GPU receipt identity/count invalid for frame {fid}.')
    if dropped:
        error(f'{dropped} SDK body receipts were dropped.')
    source_issues = metadata_mismatches(records, runs, target_width,
        require_original_display_precision=require_original_display_precision)
    errors.extend(source_issues)
    dropped_gpu = max((integer(r['gpu_completion_records_dropped'], 'gpu_completion_records_dropped')
                       for r in records if 'gpu_completion_records_dropped' in r), default=0)
    if dropped_gpu: error(f'{dropped_gpu} GPU completion records were dropped.')
    world = [f for f in ordered if f.get('world') is True]
    positive = [f for f in world if eligible[f['frame_id']]]
    origin = (positive or world)[0]['timestamp_ns'] if world else 0
    start = origin + round(warmup_seconds * SECOND)
    requested_end = start + round(duration_seconds * SECOND)
    end = max(start, min(requested_end, ordered[-1]['timestamp_ns'])) if ordered else start
    complete = bool(ordered and ordered[-1]['timestamp_ns'] >= requested_end)
    window = [f for f in ordered if start <= f['timestamp_ns'] <= end]
    samples = [f for f in window if f.get('world') is True]
    counted = [f for f in samples if f['timestamp_ns'] < end]
    times = [f['timestamp_ns'] for f in samples]
    intervals = [(b - a) / 1_000_000 for a, b in zip(times, times[1:])]
    elapsed = (end - start) / SECOND
    avg = len(counted) / elapsed if elapsed > 0 else None
    rolling = minimum_rolling_fps(times, start, end)
    stats = distribution(intervals)
    exclusions = Counter(k for f in samples for k in failures[f['frame_id']])
    excluded = [f['frame_id'] for f in samples if not eligible[f['frame_id']]]
    dimensions = sum(f.get('render_width') != target_width or f.get('render_height') != TARGET_HEIGHT for f in samples)
    ids = [f['frame_id'] for f in samples]
    missing = sum(max(0, b - a - 1) for a, b in zip(ids, ids[1:]))
    reasons = []
    if not complete: reasons.append('Capture does not contain the requested duration after original-render warmup.')
    if duration_seconds < 60: reasons.append('Original-render qualification requires at least 60 seconds of measurement.')
    if not counted or not intervals: reasons.append('Not enough unique world frames after warmup.')
    if excluded: reasons.append(f'{len(excluded)} world samples lack complete original-render/semantic evidence.')
    if len(window) != len(samples): reasons.append('Non-world samples interrupt the measurement window.')
    if dimensions: reasons.append(f'{dimensions} world samples do not render at {target_width}x1440.')
    if missing: reasons.append(f'{missing} missing frame IDs in the measurement window.')
    if errors: reasons.append(f'{len(errors)} strict original-render evidence/provenance errors in the complete capture.')
    if avg is None or avg < target_fps: reasons.append(f'Average unique original-render frame rate is below {target_fps:.15g} FPS.')
    if rolling['fps'] is None or rolling['fps'] < target_fps: reasons.append(f'Minimum rolling one-second original-render rate is below {target_fps:.15g} FPS.')
    limit = legacy['target']['p99_limit_ms']
    if stats['p99_ms'] is None or stats['p99_ms'] > limit: reasons.append(f'99th-percentile world-frame interval exceeds {limit:.15g} ms.')
    slowest = sorted(intervals, reverse=True)[:max(1, math.ceil(len(intervals) * .01))]
    return {
        'metric': ORIGINAL_RENDER_GATE, 'status': 'complete' if complete else 'incomplete',
        'steady_original_sdk_render_fps_1440p_verified': not reasons,
        'legacy_completed_update_report': legacy, 'target': legacy['target'], 'reasons': reasons,
        'metadata': runs, 'source_metadata_mismatches': source_issues,
        'measurement_scope': 'original_color_rendered_world' if samples and not excluded else 'unqualified_original_render_world',
        'warmup_origin': 'first_positive_original_render' if positive else 'first_world_unqualified',
        'warmup_seconds': warmup_seconds, 'requested_duration_seconds': duration_seconds,
        'observed_duration_seconds': elapsed, 'window_start_ns': start, 'window_end_ns': end,
        'unique_world_frames': len(counted), 'average_unique_fps': avg, 'intervals': stats,
        'minimum_rolling_1s': rolling, 'one_percent_low_fps': 1000 / statistics.fmean(slowest) if slowest and statistics.fmean(slowest) > 0 else None,
        'intervals_over_budget': sum(v > legacy['target']['interval_budget_ms'] for v in intervals),
        'dimension_mismatch_count': dimensions, 'missing_id_count': missing,
        'total_frame_records': len(frames), 'whole_capture_owned_integrity_failures': sum(not v for v in whole_integrity.values()),
        'whole_capture_positive_render_frames': sum(eligible.values()),
        'whole_capture_render_exclusion_counts': dict(Counter(k for v in failures.values() for k in v)),
        'render_exclusion_counts': dict(exclusions), 'unqualified_world_sample_count': len(excluded),
        'unqualified_world_frame_ids': excluded, 'strict_error_count': len(errors), 'strict_errors': errors[:128],
        'sdk_body_receipt_count': sum(len(v) for v in bodies.values()), 'sdk_body_receipts_dropped': dropped,
        'gpu_completion_records_dropped': dropped_gpu,
        'gpu': {'timings': distribution([gpu_ms[f['frame_id']] for f in counted if f['frame_id'] in gpu_ms]),
                'dedicated_receipt_count': sum(len(v) for v in dedicated.values()),
                'missing_or_invalid_owned_completion_count': sum(not v for v in whole_integrity.values())},
        'cpu_stages': {field: distribution([v for f in counted if (v := finite_nonnegative(f.get(field))) is not None])
                       for field in ('cpu_pump_ms', 'queue_wait_ms', 'cpu_render_ms', 'present_ms', 'gpu_wait_ms', 'drawable_wait_ms')},
        'limits': ['Original-render FPS is distinct from completed simulation-update FPS and physical scanout.',
                   'Ordinary updating/nonfresh completion is permitted only with all positive original-render evidence.',
                   'Semantic safety describes captured work, not future global state during waits or body return.',
                   'All world timings in the window are retained; exclusions never trim or reclassify legacy records.'],
    }


# Schema2 separates persistent defined history from current original color work.
# Its raw_parent is diagnostic evidence only and is never a fallback certificate.
ORIGINAL_RENDER_GATE_V2 = 'original_sdk_render_v2'
_RENDER_DEFINITION_KEYS = {'kind', 'allocation', 'epoch', 'frame_id', 'resource_version',
                           'whole_defined', 'invalidation_reasons'}
_RENDER_WRITER_KEYS = {'epoch', 'frame_id', 'interval_occurrence', 'owner', 'resource_version',
                       'accepted_color_draws', 'color_write_mask'}
_RENDER_RESOLVE_KEYS = {'epoch', 'frame_id', 'interval_occurrence', 'encoded', 'full_copy',
                        'reasons', 'region', 'offset', 'face', 'mip'}
_RENDER_LINEAGE_V2_KEYS = _RENDER_LINEAGE_KEYS | {'definition', 'writer', 'resolve', 'raw_parent'}


def _render_definition_v2(value: Any, name: str) -> None:
    value = _render_object(value, _RENDER_DEFINITION_KEYS, name)
    if _render_uint(value['kind'], f'{name}.kind', 32) not in (0, 1, 2, 3):
        raise ValueError(f'{name}.kind is unsupported')
    for key in ('allocation', 'epoch', 'frame_id', 'resource_version', 'invalidation_reasons'):
        _render_uint(value[key], f'{name}.{key}')
    _render_bool(value['whole_defined'], f'{name}.whole_defined')
    if value['invalidation_reasons'] & ~0x1f:
        raise ValueError(f'{name} invalidation reasons contain unsupported bits')


def _render_writer_v2(value: Any, name: str) -> None:
    value = _render_object(value, _RENDER_WRITER_KEYS, name)
    for key in ('epoch', 'frame_id', 'interval_occurrence', 'resource_version', 'accepted_color_draws'):
        _render_uint(value[key], f'{name}.{key}')
    _render_owner(value['owner'])
    if _render_uint(value['color_write_mask'], f'{name}.color_write_mask', 32) & ~15:
        raise ValueError(f'{name} color-write mask contains unsupported channels')


def _render_resolve_v2(value: Any, name: str) -> None:
    value = _render_object(value, _RENDER_RESOLVE_KEYS, name)
    for key in ('epoch', 'frame_id', 'interval_occurrence', 'reasons'):
        _render_uint(value[key], f'{name}.{key}')
    for key in ('encoded', 'full_copy'):
        _render_bool(value[key], f'{name}.{key}')
    for key in ('face', 'mip'):
        _render_uint(value[key], f'{name}.{key}', 32)
    for key, length in (('region', 4), ('offset', 2)):
        if not isinstance(value[key], list) or len(value[key]) != length:
            raise ValueError(f'{name}.{key} must contain exactly {length} uint32 values')
        for element in value[key]:
            _render_uint(element, f'{name}.{key} element', 32)
    if value['reasons'] & ~0x1ff:
        raise ValueError(f'{name} resolve reasons contain unsupported bits')


def _render_lineage_v2(value: Any) -> bool:
    value = _render_object(value, _RENDER_LINEAGE_V2_KEYS, 'render_lineage v2')
    if _render_uint(value['schema'], 'lineage schema', 32) != 2:
        raise ValueError('original_sdk_render_v2 requires lineage schema2 without schema mixing')
    owner = _render_owner(value['owner'])
    for key in ('epoch', 'frame_id', 'interval_occurrence', 'swap_occurrence', 'reasons',
                'source_color_clears', 'source_color_draws'):
        _render_uint(value[key], f'lineage.{key}')
    for key in ('enabled', 'sealed', 'complete'):
        _render_bool(value[key], f'lineage.{key}')
    for key in ('present_object', 'present_storage', 'present_format'):
        _render_uint(value[key], f'lineage.{key}', 32)
    if value['reasons'] & ~0x7fff:
        raise ValueError('lineage v2 reasons contain unsupported bits')
    c = _render_object(value['counts'], {'color_clears', 'color_draws', 'resolves', 'presents'}, 'lineage counts')
    for key, item in c.items():
        _render_uint(item, f'lineage.counts.{key}')
    resources = [_render_resource(value[k], k) for k in ('source', 'resolved', 'target')]
    _render_definition_v2(value['definition'], 'definition')
    _render_writer_v2(value['writer'], 'writer')
    _render_resolve_v2(value['resolve'], 'resolve')
    raw = _render_object(value['raw_parent'],
        {'source', 'definition', 'writer', 'resolve', 'source_color_clears', 'source_color_draws'}, 'raw_parent')
    _render_resource(raw['source'], 'raw_parent.source')
    _render_definition_v2(raw['definition'], 'raw_parent.definition')
    _render_writer_v2(raw['writer'], 'raw_parent.writer')
    _render_resolve_v2(raw['resolve'], 'raw_parent.resolve')
    for key in ('source_color_clears', 'source_color_draws'):
        _render_uint(raw[key], f'raw_parent.{key}')
    d, w, r = value['definition'], value['writer'], value['resolve']
    expected = bool(value['enabled'] and not value['reasons'] and value['source_color_draws']
        and d['whole_defined'] and w['accepted_color_draws'] and r['encoded'] and r['full_copy']
        and not r['reasons'] and c['presents'] == 1 and c['resolves'])
    if value['complete'] != expected:
        raise ValueError('lineage v2 complete flag contradicts certified raw evidence')
    if value['complete']:
        source = value['source']
        if (not value['sealed'] or not value['epoch'] or not value['frame_id']
                or not value['interval_occurrence'] or not value['swap_occurrence'] or not all(owner)
                or not all(resources) or not value['present_object']
                or len({value[k]['allocation'] for k in ('source', 'resolved', 'target')}) != 3
                or value['source_color_clears'] > c['color_clears']
                or value['source_color_draws'] > c['color_draws']):
            raise ValueError('complete lineage v2 contradicts resource/owner/count evidence')
        if (len({(value[k]['width'], value[k]['height']) for k in ('source', 'resolved', 'target')}) != 1
                or value['resolved']['key'] != (value['present_object'] << 32 | value['present_storage'])
                or value['resolved']['format'] != {54: 90, 6: 70, 26: 110, 23: 55}.get(value['present_format'])):
            raise ValueError('complete lineage v2 contradicts full-copy extents/frontbuffer format or storage')
        if (d['kind'] not in (1, 2, 3) or not d['allocation'] or d['allocation'] != source['allocation']
                or d['epoch'] != value['epoch'] or not 0 < d['frame_id'] <= value['frame_id']
                or not 0 < d['resource_version'] < source['version'] or d['invalidation_reasons']):
            raise ValueError('complete lineage v2 lacks matching defined-resource origin')
        if (any(w[k] != value[k] for k in ('epoch', 'frame_id', 'interval_occurrence', 'owner'))
                or w['resource_version'] != source['version'] or not 0 < w['color_write_mask'] <= 15
                or not w['color_write_mask'] & 0xE
                or not w['accepted_color_draws'] or w['accepted_color_draws'] != value['source_color_draws']):
            raise ValueError('complete lineage v2 lacks current original color writer')
        if (any(r[k] != value[k] for k in ('epoch', 'frame_id', 'interval_occurrence'))
                or r['region'] != [0, 0, source['width'], source['height']] or r['offset'] != [0, 0]
                or r['face'] or r['mip']):
            raise ValueError('complete lineage v2 lacks exact current full-source/full-destination resolve')
        if any(value[k] != raw[k] for k in ('source', 'definition', 'writer', 'resolve',
                                           'source_color_clears', 'source_color_draws')):
            raise ValueError('certified lineage v2 disagrees with selected raw resolve parent')
    return value['complete']


def _analyze_original_render_v2(records: list[dict[str, Any]], legacy: dict[str, Any], *,
        warmup_seconds: float, duration_seconds: float, target_fps: float, target_width: int,
        require_original_display_precision: bool) -> dict[str, Any]:
    errors: list[str] = []
    def error(message: str) -> None:
        errors.append(message)
    runs = [r for r in records if r.get('type') == 'run']
    if not runs or any(r.get('render_frame_gate') != ORIGINAL_RENDER_GATE_V2 for r in runs):
        error('Every run must explicitly declare render_frame_gate=original_sdk_render_v2.')
    statuses = [r for r in records if r.get('type') == 'render_witness_status']
    dropped = 0
    if len(statuses) != 1:
        error('Exactly one final render_witness_status record is required.')
    for status in statuses:
        try:
            _render_object(status, {'type', 'schema', 'dropped_body_receipts'}, 'render_witness_status')
            if _render_uint(status['schema'], 'status schema', 32) != 1:
                raise ValueError('unsupported render witness status schema')
            dropped = max(dropped, _render_uint(status['dropped_body_receipts'], 'dropped_body_receipts'))
            if records.index(status) != len(records) - 1:
                error('render_witness_status must be the final capture record.')
        except ValueError as exc:
            error(str(exc))
    frames: list[dict[str, Any]] = []
    seen: set[int] = set()
    dedicated: dict[int, list[dict[str, Any]]] = {}
    bodies: dict[tuple[int, int], list[dict[str, Any]]] = {}
    body_valid: dict[int, bool] = {}
    swap_ids: set[int] = set()
    for index, r in enumerate(records):
        kind = r.get('type')
        if kind == 'gpu':
            dedicated.setdefault(integer(r.get('frame_id'), 'GPU frame_id'), []).append(r)
        elif kind == 'frame':
            fid = integer(r.get('frame_id'), 'frame_id')
            if fid in seen:
                error(f'Duplicate frame {fid}.')
            else:
                frames.append(r); seen.add(fid)
        elif kind == 'render_swap_receipt':
            try:
                body_valid[id(r)] = _render_body(r)
                key = r['epoch'], r['frame_id']
                bodies.setdefault(key, []).append(r)
                if r['swap_occurrence']:
                    if r['swap_occurrence'] in swap_ids:
                        error(f'Duplicate SDK swap occurrence {r["swap_occurrence"]}.')
                    swap_ids.add(r['swap_occurrence'])
            except ValueError as exc:
                error(f'Body record {index}: {exc}')
    ordered = sorted(frames, key=lambda f: (f['timestamp_ns'], f['frame_id']))
    if ordered != frames:
        error('Frame records are out of timestamp/frame order.')
    if any(a['timestamp_ns'] >= b['timestamp_ns'] or a['frame_id'] >= b['frame_id']
           for a, b in zip(frames, frames[1:])):
        error('Frame timestamps or IDs are not strictly increasing.')
    eligible: dict[int, bool] = {}
    failures: dict[int, list[str]] = {}
    positive_swaps: set[int] = set()
    positive_intervals: set[int] = set()
    whole_integrity: dict[int, bool] = {}
    gpu_ms: dict[int, float] = {}
    allocation_properties: dict[int, tuple] = {}
    allocation_versions: dict[int, int] = {}
    for f in ordered:
        fid = f['frame_id']; bad: list[str] = []
        # Preserve the independent native UI/pointer predicate. Captured guest
        # semantic safety cannot certify native menu/pointer state.
        if 'native_ui_safe' not in f:
            bad.append('native_ui_unknown')
        elif type(f['native_ui_safe']) is not bool:
            error(f'Frame {fid}: native_ui_safe must be a boolean.')
            bad.append('native_ui_malformed')
        elif f['native_ui_safe']:
            if f.get('world') is not True or f.get('gui_active') is not False:
                error(f'Frame {fid}: native_ui_safe contradicts world/gui_active evidence.')
                bad.append('native_ui_malformed')
        else:
            bad.append('native_ui_unsafe')
        if f.get('gui_active') is not False:
            bad.append('native_gui_unsafe_or_unknown')
        source_proof = complete_integrity_proof(f.get('source_integrity'), fid)
        encode_proof = complete_integrity_proof(f.get('encode_integrity'), fid)
        gs = dedicated.get(fid, [])
        g = gs[0] if len(gs) == 1 else None
        gd = finite_nonnegative(g.get('gpu_ms')) if g else None
        gp = complete_integrity_proof(g.get('encode_integrity'), fid) if g else None
        intact = bool(type(f.get('integrity_schema')) is int and f['integrity_schema'] == 1
            and type(f.get('integrity_epoch')) is int and f['integrity_epoch'] > 0
            and source_proof and encode_proof and source_proof[0] == encode_proof[0] == f['integrity_epoch']
            and g and type(g.get('integrity_schema')) is int and g['integrity_schema'] == 1
            and type(g.get('integrity_epoch')) is int and g['integrity_epoch'] == f['integrity_epoch']
            and g.get('gpu_success') is True and gp == encode_proof and gd is not None and gd > 0)
        whole_integrity[fid] = intact
        if not intact:
            error(f'Frame {fid} lacks unique complete source/encode/dedicated-owned-GPU proof.')
            bad.append('owned_integrity')
        elif gd is not None:
            gpu_ms[fid] = gd
        # Inline completion may refer to an older frame. It must name that
        # exact dedicated receipt; neither the current frame nor a clean later
        # receipt can repair contradictory inline evidence.
        completed = f.get('completed_gpu_frame')
        if completed is not None:
            try:
                _render_uint(completed, 'completed_gpu_frame')
                if completed:
                    matches = dedicated.get(completed, [])
                    inline = complete_integrity_proof(f.get('completed_integrity'), completed)
                    timing = finite_nonnegative(f.get('gpu_ms'))
                    own = matches[0] if len(matches) == 1 else None
                    own_timing = finite_nonnegative(own.get('gpu_ms')) if own else None
                    if (completed > fid or not own or not inline or inline != complete_integrity_proof(own.get('encode_integrity'), completed)
                            or f.get('gpu_success') is not True or own.get('gpu_success') is not True
                            or type(f.get('integrity_epoch')) is not int or inline[0] != f['integrity_epoch']
                            or own.get('integrity_epoch') != f['integrity_epoch']
                            or timing is None or timing <= 0 or own_timing is None or own_timing <= 0
                            or not math.isclose(timing, own_timing, rel_tol=1e-6, abs_tol=1e-6)):
                        raise ValueError('inline GPU completion does not match its actual dedicated frame/epoch/proof/timing')
            except ValueError as exc:
                error(f'Frame {fid}: {exc}'); bad.append('inline_gpu_association')
        try:
            dropped = max(dropped, _render_uint(f.get('render_swap_receipts_dropped'), 'render_swap_receipts_dropped'))
        except ValueError as exc:
            error(f'Frame {fid}: {exc}')
        s, l = f.get('source_render_witness'), f.get('render_lineage')
        source_ok = lineage_ok = False
        if s is None:
            bad.append('source_unknown')
        else:
            try:
                source_ok = _render_source(s)
                if (s['epoch'] and s['epoch'] != f.get('integrity_epoch')) or (s['frame_id'] and s['frame_id'] != fid):
                    raise ValueError('source witness belongs to a different epoch/frame')
                if s['epoch'] and s['frame_id'] and isinstance(f.get('source_integrity'), dict):
                    c, p = s['counts'], f['source_integrity'].get('counts', {})
                    pairs = {'started': 'attempted', 'accepted': 'accepted', 'safe_empty': 'safe_empty',
                             'rejected': 'rejected', 'outcome_unknown': 'unknown', 'outstanding': 'outstanding'}
                    if any(c[a] != p.get(b) for a, b in pairs.items()):
                        raise ValueError('source render counts disagree with owned source integrity')
                if not source_ok: bad.append('source_incomplete')
                if not _semantic_render_safe(s['semantic_safety']): bad.append('semantic_safety')
                if (s['semantic_identity_first'] != s['semantic_identity_last']
                        or s['semantic_identity_exhausted']):
                    bad.append('semantic_identity_changed_or_exhausted')
            except ValueError as exc:
                error(f'Frame {fid}: {exc}'); bad.append('source_malformed'); source_ok = False
        if l is None:
            bad.append('lineage_unknown')
        else:
            try:
                lineage_ok = _render_lineage_v2(l)
                for name in ('source', 'resolved', 'target'):
                    resource = l[name]
                    allocation = resource['allocation']
                    if not allocation:
                        continue
                    properties = tuple(resource[k] for k in ('key', 'width', 'height', 'format'))
                    if allocation in allocation_properties and allocation_properties[allocation] != properties:
                        raise ValueError('nonreused allocation identity changes resource key/shape/format')
                    allocation_properties.setdefault(allocation, properties)
                    if lineage_ok:
                        if allocation in allocation_versions and resource['version'] <= allocation_versions[allocation]:
                            raise ValueError('complete current-frame lineage replays a prior resource write version')
                        allocation_versions[allocation] = resource['version']
                if (l['epoch'] and l['epoch'] != f.get('integrity_epoch')) or (l['frame_id'] and l['frame_id'] != fid):
                    raise ValueError('lineage belongs to a different epoch/frame')
                if not lineage_ok: bad.append('lineage_incomplete')
                if lineage_ok and (l['target']['width'] != f.get('render_width')
                                   or l['target']['height'] != f.get('render_height')):
                    raise ValueError('complete lineage dimensions disagree with actual frame dimensions')
                if lineage_ok and any(isinstance(run.get('display_precision'), dict)
                        and l['target']['format'] != run['display_precision'].get('target_format') for run in runs):
                    raise ValueError('complete lineage target format disagrees with run display precision')
                if lineage_ok:
                    definition = l['definition']
                    init_frame = definition['frame_id']
                    init_rows = dedicated.get(init_frame, [])
                    if (not whole_integrity.get(init_frame, False) or len(init_rows) != 1
                            or init_rows[0].get('integrity_epoch') != definition['epoch']):
                        error(f'Frame {fid}: defined origin lacks its actual successful owned GPU frame.')
                        bad.append('initialization_gpu_missing_or_failed')
                if not l['source_color_draws'] or not l['writer']['accepted_color_draws']:
                    bad.append('current_color_world_work_missing')
            except ValueError as exc:
                error(f'Frame {fid}: {exc}'); bad.append('lineage_malformed'); lineage_ok = False
        frame_epoch = f.get('integrity_epoch')
        bs = bodies.get((frame_epoch, fid), []) if type(frame_epoch) is int else []
        body_ok = len(bs) == 1 and body_valid.get(id(bs[0]), False)
        if len(bs) > 1: error(f'Frame {fid} has multiple SDK body receipts.')
        if not body_ok: bad.append('sdk_body_missing_or_incomplete')
        if source_ok and lineage_ok:
            common = ('epoch', 'frame_id', 'interval_occurrence', 'swap_occurrence', 'owner')
            if any(s[k] != l[k] for k in common) or s['frontbuffer'] != l['present_object']:
                error(f'Frame {fid} source/lineage association mismatch.'); bad.append('association_mismatch')
            if source_proof and (not source_proof[2][0] or not encode_proof or not encode_proof[2][0]):
                bad.append('zero_owned_world_work')
            if body_ok:
                b = bs[0]
                if any(s[k] != b[k] for k in common) or any(s[k] != b[k] for k in ('sdk_caller', 'frontbuffer')):
                    error(f'Frame {fid} SDK receipt association mismatch.'); bad.append('association_mismatch')
            if s['swap_occurrence'] in positive_swaps or s['interval_occurrence'] in positive_intervals:
                error(f'Frame {fid} reuses a source interval/SDK swap across frames.'); bad.append('replayed_sdk_interval')
            positive_swaps.add(s['swap_occurrence']); positive_intervals.add(s['interval_occurrence'])
        if f.get('world') is not True: bad.append('not_world')
        eligible[fid] = not bad
        failures[fid] = bad
    frame_keys = {(f['integrity_epoch'], f['frame_id']) for f in ordered if type(f.get('integrity_epoch')) is int}
    for (epoch, fid), bs in bodies.items():
        if any(body_valid.get(id(b), False) for b in bs) and (epoch, fid) not in frame_keys:
            error(f'Complete SDK body receipt has no captured epoch/frame: {epoch}/{fid}.')
    for fid, gs in dedicated.items():
        if fid not in seen or len(gs) != 1:
            error(f'Dedicated GPU receipt identity/count invalid for frame {fid}.')
    if dropped:
        error(f'{dropped} SDK body receipts were dropped.')
    source_issues = metadata_mismatches(records, runs, target_width,
        require_original_display_precision=require_original_display_precision)
    errors.extend(source_issues)
    dropped_gpu = max((integer(r['gpu_completion_records_dropped'], 'gpu_completion_records_dropped')
                       for r in records if 'gpu_completion_records_dropped' in r), default=0)
    if dropped_gpu: error(f'{dropped_gpu} GPU completion records were dropped.')
    world = [f for f in ordered if f.get('world') is True]
    positive = [f for f in world if eligible[f['frame_id']]]
    origin = (positive or world)[0]['timestamp_ns'] if world else 0
    start = origin + round(warmup_seconds * SECOND)
    requested_end = start + round(duration_seconds * SECOND)
    end = max(start, min(requested_end, ordered[-1]['timestamp_ns'])) if ordered else start
    complete = bool(ordered and ordered[-1]['timestamp_ns'] >= requested_end)
    window = [f for f in ordered if start <= f['timestamp_ns'] <= end]
    samples = [f for f in window if f.get('world') is True]
    counted = [f for f in samples if f['timestamp_ns'] < end]
    times = [f['timestamp_ns'] for f in samples]
    intervals = [(b - a) / 1_000_000 for a, b in zip(times, times[1:])]
    elapsed = (end - start) / SECOND
    avg = len(counted) / elapsed if elapsed > 0 else None
    rolling = minimum_rolling_fps(times, start, end)
    stats = distribution(intervals)
    exclusions = Counter(k for f in samples for k in failures[f['frame_id']])
    excluded = [f['frame_id'] for f in samples if not eligible[f['frame_id']]]
    dimensions = sum(f.get('render_width') != target_width or f.get('render_height') != TARGET_HEIGHT for f in samples)
    ids = [f['frame_id'] for f in samples]
    missing = sum(max(0, b - a - 1) for a, b in zip(ids, ids[1:]))
    reasons = []
    if not complete: reasons.append('Capture does not contain the requested duration after original-render warmup.')
    if duration_seconds < 60: reasons.append('Original-render qualification requires at least 60 seconds of measurement.')
    if not counted or not intervals: reasons.append('Not enough unique world frames after warmup.')
    if excluded: reasons.append(f'{len(excluded)} world samples lack complete original-render/semantic evidence.')
    if len(window) != len(samples): reasons.append('Non-world samples interrupt the measurement window.')
    if dimensions: reasons.append(f'{dimensions} world samples do not render at {target_width}x1440.')
    if missing: reasons.append(f'{missing} missing frame IDs in the measurement window.')
    if errors: reasons.append(f'{len(errors)} strict original-render evidence/provenance errors in the complete capture.')
    if avg is None or avg < target_fps: reasons.append(f'Average unique original-render frame rate is below {target_fps:.15g} FPS.')
    if rolling['fps'] is None or rolling['fps'] < target_fps: reasons.append(f'Minimum rolling one-second original-render rate is below {target_fps:.15g} FPS.')
    limit = legacy['target']['p99_limit_ms']
    if stats['p99_ms'] is None or stats['p99_ms'] > limit: reasons.append(f'99th-percentile world-frame interval exceeds {limit:.15g} ms.')
    slowest = sorted(intervals, reverse=True)[:max(1, math.ceil(len(intervals) * .01))]
    return {
        'metric': ORIGINAL_RENDER_GATE_V2, 'status': 'complete' if complete else 'incomplete',
        'steady_original_sdk_render_fps_1440p_verified': not reasons,
        'legacy_completed_update_report': legacy, 'target': legacy['target'], 'reasons': reasons,
        'metadata': runs, 'source_metadata_mismatches': source_issues,
        'measurement_scope': 'original_color_rendered_world' if samples and not excluded else 'unqualified_original_render_world',
        'warmup_origin': 'first_positive_original_render' if positive else 'first_world_unqualified',
        'warmup_seconds': warmup_seconds, 'requested_duration_seconds': duration_seconds,
        'observed_duration_seconds': elapsed, 'window_start_ns': start, 'window_end_ns': end,
        'unique_world_frames': len(counted), 'average_unique_fps': avg, 'intervals': stats,
        'minimum_rolling_1s': rolling, 'one_percent_low_fps': 1000 / statistics.fmean(slowest) if slowest and statistics.fmean(slowest) > 0 else None,
        'intervals_over_budget': sum(v > legacy['target']['interval_budget_ms'] for v in intervals),
        'dimension_mismatch_count': dimensions, 'missing_id_count': missing,
        'total_frame_records': len(frames), 'whole_capture_owned_integrity_failures': sum(not v for v in whole_integrity.values()),
        'whole_capture_positive_render_frames': sum(eligible.values()),
        'whole_capture_render_exclusion_counts': dict(Counter(k for v in failures.values() for k in v)),
        'render_exclusion_counts': dict(exclusions), 'unqualified_world_sample_count': len(excluded),
        'unqualified_world_frame_ids': excluded, 'strict_error_count': len(errors), 'strict_errors': errors[:128],
        'sdk_body_receipt_count': sum(len(v) for v in bodies.values()), 'sdk_body_receipts_dropped': dropped,
        'gpu_completion_records_dropped': dropped_gpu,
        'gpu': {'timings': distribution([gpu_ms[f['frame_id']] for f in counted if f['frame_id'] in gpu_ms]),
                'dedicated_receipt_count': sum(len(v) for v in dedicated.values()),
                'missing_or_invalid_owned_completion_count': sum(not v for v in whole_integrity.values())},
        'cpu_stages': {field: distribution([v for f in counted if (v := finite_nonnegative(f.get(field))) is not None])
                       for field in ('cpu_pump_ms', 'queue_wait_ms', 'cpu_render_ms', 'present_ms', 'gpu_wait_ms', 'drawable_wait_ms')},
        'limits': ['Original-render FPS is distinct from completed simulation-update FPS and physical scanout.',
                   'Ordinary updating/nonfresh completion is permitted only with all positive original-render evidence.',
                   'Schema2 defined history is distinct from current original color work; initialization owns a successful GPU receipt.',
                   'Raw failed-parent diagnostics are type checked only and never substitute for certified lineage.',
                   'Semantic safety describes captured work, not future global state during waits or body return.',
                   'All world timings in the window are retained; exclusions never trim or reclassify legacy records.'],
    }


def analyze(records: Iterable[dict[str, Any]], *, warmup_seconds: float = 10,
            duration_seconds: float = 60, target_fps: float = TARGET_FPS,
            target_width: int = TARGET_WIDTH, require_original_display_precision: bool = False,
            render_frame_gate: str | None = None) -> dict[str, Any]:
    if render_frame_gate is not None and render_frame_gate not in (ORIGINAL_RENDER_GATE, ORIGINAL_RENDER_GATE_V2):
        raise ValueError('render_frame_gate must be None, original_sdk_render_v1 or original_sdk_render_v2')
    records = list(records)
    legacy = _analyze_legacy_v2(records, warmup_seconds=warmup_seconds,
        duration_seconds=duration_seconds, target_fps=target_fps, target_width=target_width,
        require_original_display_precision=require_original_display_precision)
    if render_frame_gate is None:
        return legacy
    if render_frame_gate == ORIGINAL_RENDER_GATE_V2:
        return _analyze_original_render_v2(records, legacy, warmup_seconds=warmup_seconds,
            duration_seconds=duration_seconds, target_fps=positive_finite_target_fps(target_fps),
            target_width=positive_target_width(target_width),
            require_original_display_precision=require_original_display_precision)
    return _analyze_original_render(records, legacy, warmup_seconds=warmup_seconds,
        duration_seconds=duration_seconds, target_fps=positive_finite_target_fps(target_fps),
        target_width=positive_target_width(target_width),
        require_original_display_precision=require_original_display_precision)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture', type=Path)
    parser.add_argument('--warmup-seconds', type=float, default=10)
    parser.add_argument('--duration-seconds', type=float, default=60)
    parser.add_argument('--target-fps', type=float, default=TARGET_FPS,
                        help='Positive finite qualification target; defaults to 300 FPS')
    parser.add_argument('--target-width', type=int, default=TARGET_WIDTH,
                        help='Positive integer native render width at 1440 pixels high; defaults to 2560')
    parser.add_argument('--require-original-display-precision', action='store_true',
                        help='Require actual original10 display target and calibration formats 90/90; historical default is unchanged')
    parser.add_argument('--render-frame-gate', choices=(ORIGINAL_RENDER_GATE, ORIGINAL_RENDER_GATE_V2),
                        help='Explicit original SDK render metric; default keeps completed-update lifecycle v2')
    parser.add_argument('--output', type=Path, help='Also save the JSON report to this path')
    args = parser.parse_args()
    try:
        target_fps = positive_finite_target_fps(args.target_fps)
        target_width = positive_target_width(args.target_width)
        report = analyze(load_records(args.capture), warmup_seconds=args.warmup_seconds,
                         duration_seconds=args.duration_seconds, target_fps=target_fps,
                         target_width=target_width,
                         require_original_display_precision=args.require_original_display_precision,
                         render_frame_gate=args.render_frame_gate)
        rendered = json.dumps(report, indent=2, allow_nan=False) + '\n'
        if args.output:
            args.output.write_text(rendered)
        print(rendered, end='')
    except (OSError, ValueError) as error:
        parser.error(str(error))
    # Analysis is useful even if a performance target has not yet been met.
    return 0


if __name__ == '__main__':
    sys.exit(main())
