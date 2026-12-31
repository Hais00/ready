#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
import json
from pathlib import Path
import tempfile
import unittest

from analyze_run import ROW, MS, InplaceWindow, Trace, TraceError, inplace_sample, summarize

T = 100 * MS


def row(kind, start, stop, a=0, b=0, c=0, d=0):
    return ROW.pack(kind, T + start * MS, T + stop * MS, a, b, c, d, 0)


class AnalyzeRunTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.run_dir = Path(work.name)
        (self.run_dir / 'raw').mkdir()

    def write(self, name, *rows):
        (self.run_dir / 'raw' / name).write_bytes(b''.join(rows))

    def result(self, *segments):
        return summarize(Trace(self.run_dir), self.run_dir, segments)

    def test_pipeline_gpu_time_requires_one_complete_pair_and_keeps_run_local_aliases(self):
        self.write('host-1.rnp', row(1, 0, 1), row(1, 99, 100))
        self.write('renderer-2.rnp',
                   row(88, 2, 2, 1, 3 + (17 << 32), 5, 2),
                   row(88, 3, 3, 2, 0, 4, 2),
                   row(88, 4, 4, 3, 0, 0, 0),
                   row(88, 5, 5, 4, 3, 0, 2),
                   row(89, 6, 6, 2, 1, 7654321, 0),
                   row(90, 6, 6, 2, 400, 0, 0),
                   row(90, 6, 6, 2, 400, 0, 0),
                   row(89, 7, 7, 1, 1, 7654321, 0),
                   row(90, 7, 7, 1, 0, 0, 0),
                   row(89, 8, 8, 4, 2, 7654322, 2))
        info = self.result()['windows'][0]['pipeline_gpu_samples']
        self.assertEqual(info['coverage']['measured'], 1)
        self.assertEqual(info['coverage']['missing_or_duplicate_timing'], 1)
        self.assertEqual(info['coverage']['no_single_encoded_launch'], 1)
        self.assertEqual(info['selected_ops_by_stage']['indirect_draw'], 17)
        self.assertEqual(info['coverage']['stride_skip'], 1)
        compute = info['ranked_anonymous_pipelines']['compute']
        self.assertEqual(compute[0]['completion_frontier_delta']['median_ms'], 0)
        self.assertEqual(info['ranked_anonymous_pipelines']['draw'], [])
        self.assertEqual(compute[0]['run_local_alias'], 7654321)
        self.assertEqual(compute[0]['candidate_weighted_measured_delta_ms'], 0)

    def test_renderer_frame_costs_only_sum_complete_disjoint_intervals(self):
        self.write('host-1.rnp', row(1, 0, 1), row(1, 99, 100))
        self.write('renderer-2.rnp',
                   row(78, 0, 10, 1, 2, 3, 4),
                   row(78, 10, 20, 2, 3, 4, 5),
                   # No row across a pause/reset. Resume with a new baseline.
                   row(78, 30, 40, 4, 5, 6, 7),
                   row(78, 40, 45, 99, 99, 99, 99),
                   row(78, 44, 49, 99, 99, 99, 99),
                   row(78, 80, 90, 8, 9, 10, 11),
                   row(78, 91, 91, 99, 99, 99, 99),
                   row(78, 93, 92, 99, 99, 99, 99))
        result = self.result((.005, .045), (.021, .029), (.010, .020))
        whole, segment, reset, exact = (w['renderer_frame_costs'] for w in result['windows'])
        self.assertEqual(result['renderer_frame_cost_invalid_rows'], 2)
        self.assertEqual(result['inplace_serials_without_work_match'], 0)
        self.assertEqual(whole['complete_intervals'], 4)
        self.assertEqual(whole['covered_ms'], 40)
        self.assertEqual(whole['overlapping_intervals_excluded'], 2)
        self.assertEqual(segment, {
            'complete_intervals': 2, 'partial_intervals_excluded': 1,
            'overlapping_intervals_excluded': 2, 'covered_ms': 20,
            'delta': {'terminal_blit_barriers_folded': 6, 'buffer_sets_previous': 8,
                      'buffer_sets_written': 10, 'bound_dispatches': 12},
        })
        self.assertIsNone(reset['delta'])
        self.assertEqual(exact['partial_intervals_excluded'], 0)
        self.assertEqual(exact['complete_intervals'], 1)

    def test_descriptor_write_costs_require_unique_complete_companion_intervals(self):
        self.write('host-1.rnp', row(1, 0, 1), row(1, 99, 100))
        self.write('renderer-2.rnp',
                   row(79, 10, 20, 0, 0),   # producer order is not the pairing key
                   row(78, 0, 10), row(79, 0, 10, 20, 13),
                   row(78, 10, 20),
                   row(78, 30, 40), row(79, 30, 40, 9, 4),
                   row(78, 40, 50), row(79, 40, 50, 1, 2),
                   row(78, 50, 60), row(79, 50, 60, 2, 1), row(79, 50, 60, 2, 1),
                   row(79, 60, 70, 2, 2),  # no row 78 at this interval
                   row(78, 70, 80), row(79, 70, 80, 2, 1, 1),
                   row(78, 80, 85), row(78, 84, 90), row(79, 80, 85, 2, 1),
                   row(79, 91, 91, 2, 1), row(79, 110, 120, 99, 99))
        result = self.result((.005, .035), (.050, .070))
        self.assertEqual(result['measured_s'], .1)
        self.assertEqual(result['renderer_frame_cost_invalid_rows'], 0)
        self.assertEqual(result['renderer_descriptor_write_invalid_rows'], 3)
        whole, clipped, excluded = (w['renderer_descriptor_write_costs'] for w in result['windows'])
        self.assertEqual(whole, {
            'complete_intervals': 3, 'partial_intervals_excluded': 0,
            'duplicate_intervals_excluded': 1, 'malformed_intervals_excluded': 2,
            'unpaired_intervals_excluded': 2, 'covered_ms': 30, 'coverage_pct': 30,
            'delta': {'descriptor_slots_written': 29, 'descriptor_encodings_skipped': 17},
        })
        self.assertEqual(clipped['complete_intervals'], 1)
        self.assertEqual(clipped['partial_intervals_excluded'], 2)
        self.assertEqual(clipped['covered_ms'], 10)
        self.assertEqual(clipped['delta'],
                         {'descriptor_slots_written': 0, 'descriptor_encodings_skipped': 0})
        self.assertEqual(excluded['duplicate_intervals_excluded'], 1)
        self.assertEqual(excluded['unpaired_intervals_excluded'], 1)
        self.assertIsNone(excluded['delta'])

    def test_descriptor_versions_require_complete_consistent_exact_intervals(self):
        self.write('host-1.rnp', row(1, 0, 1), row(1, 99, 100),
                   row(87, 0, 10, 4, 10))
        self.write('renderer-2.rnp',
                   row(87, 0, 10, 3, 5), row(78, 0, 10, 0, 2, 4, 10),
                   row(86, 0, 10, 1, 1, 2),
                   row(78, 10, 20, 0, 0, 1, 1), row(86, 10, 20),
                   row(87, 10, 20),  # classified sum smaller than sets written
                   row(78, 20, 30, 0, 2, 0, 2), row(86, 20, 30),
                   row(87, 20, 30, 1),  # too many hits for the bound count
                   row(78, 30, 40), row(86, 30, 40),  # missing companion
                   row(87, 31, 40),  # a different interval does not match
                   row(78, 40, 50), row(86, 40, 50),
                   row(87, 40, 50), row(87, 40, 50),
                   row(78, 50, 60), row(86, 50, 60),
                   row(87, 50, 60, 0, 0, 1),  # reserved field
                   row(78, 60, 70), row(78, 65, 75),
                   row(86, 60, 70), row(87, 60, 70),  # duplicate coverage in row 78
                   row(78, 80, 90),  # legacy interval
                   row(86, 99, 99))  # invalid timestamps never extend the window
        result = self.result((.005, .045), (.080, .090))
        self.assertEqual(result['renderer_descriptor_version_invalid_rows'], 3)
        whole, clipped, legacy = (w['renderer_descriptor_versions'] for w in result['windows'])
        self.assertEqual(whole['complete_intervals'], 1)
        self.assertEqual(whole['covered_ms'], 10)
        self.assertEqual(whole['duplicate_intervals_excluded'], 1)
        self.assertEqual(whole['malformed_intervals_excluded'], 1)
        self.assertEqual(whole['inconsistent_intervals_excluded'], 2)
        self.assertEqual(whole['unpaired_intervals_excluded'], 3)
        self.assertEqual(whole['delta'], {
            'cold_or_layout_misses': 1, 'uniform_offset_or_range_misses': 1,
            'inline_slice_misses': 2, 'other_or_mixed_misses': 0, 'older_version_hits': 3,
            'address_only_dispatches': 5, 'immediately_previous_hits': 2,
            'sets_written': 4, 'bound_dispatches': 10,
        })
        self.assertEqual(clipped['partial_intervals_excluded'], 1)
        self.assertIsNone(clipped['delta'])
        self.assertIsNone(legacy['delta'])

    def test_render_optimization_hits_count_only_unique_aligned_whole_intervals(self):
        self.write('host-1.rnp', row(1, 0, 1), row(1, 99, 100),
                   row(91, 0, 10, 99, 99, 99, 99))
        self.write('renderer-2.rnp',
                   row(91, 0, 10, 1, 1, 2, 3), row(78, 0, 10),
                   row(78, 10, 20), row(91, 10, 20, 4, 0, 1, 2),
                   row(78, 20, 30), row(91, 20, 30), row(91, 20, 30),
                   row(78, 30, 40), row(91, 30, 40, 0, 2, 0, 1),
                   row(78, 40, 50), row(91, 41, 50),
                   row(78, 50, 60), row(78, 59, 70), row(91, 50, 60),
                   row(91, 85, 84), row(78, 90, 95))
        result = self.result((.005, .020), (.090, .095))
        whole, clipped, legacy = (w['renderer_render_optimization_hits'] for w in result['windows'])
        self.assertEqual(result['renderer_render_optimization_invalid_rows'], 3)
        self.assertEqual(whole['complete_intervals'], 2)
        self.assertEqual(whole['duplicate_intervals_excluded'], 1)
        self.assertEqual(whole['malformed_intervals_excluded'], 1)
        self.assertEqual(whole['unpaired_intervals_excluded'], 2)
        self.assertEqual(whole['covered_ms'], 20)
        self.assertEqual(whole['delta'], {
            'indexed_rebases_avoiding_bind': 5, 'repeated_render_clears_elided': 1,
            'terminal_pass_home_barriers_folded': 3, 'renderings_joined': 5,
        })
        self.assertEqual(clipped['complete_intervals'], 1)
        self.assertEqual(clipped['partial_intervals_excluded'], 1)
        self.assertIsNone(legacy['delta'])

    def test_transfer_counters_stay_separate_and_host_elapsed_clips_to_window(self):
        mib = 1 << 20
        self.write('host-1.rnp', row(1, 0, 3, 1, 1024, T + MS),
                   row(1, 15, 17, 2, 1024, T + 16 * MS))
        self.write('metal-3.rnp', row(49, 2, 4, 2, 3, mib // 2, 4))
        self.write('renderer-2.rnp',
                   row(50, 1, 5, 5, 4, mib // 4),
                   row(50, 3, 7, d=mib // 8),
                   row(51, 7, 7, a=2),
                   row(52, 4, 4, 4, mib // 2, 3, 2),
                   row(26, 3, 7, a=1),
                   row(27, 7, 8, 1, 1024),
                   row(21, 8, 10, 55),
                   row(36, 10, 15, c=14, d=T + 11 * MS),
                   row(21, 17, 20, 56))
        whole, segment = [window['memory_transfer_and_host_sync']
                          for window in self.result((.002, .006))['windows']]
        self.assertEqual(whole['decoded_frames'], 2)
        self.assertTrue(whole['metal_transfer_trace_available'])
        counters = whole['logical_counters']
        self.assertEqual(counters['twin_collection']['byte_rates']['collected_bytes'],
                         {'mib_per_s': 25, 'bytes_per_decoded_frame': mib // 4})
        self.assertEqual(counters['twin_refresh']['normal_copy_bytes'], mib // 4)
        self.assertEqual(counters['twin_refresh']['early_twin_queued_bytes'], mib // 8)
        self.assertEqual(counters['runtime_early_copy']['copy_bytes'], mib // 2)
        self.assertEqual(counters['runtime_early_copy']['batches_recorded'], 3)
        self.assertEqual(counters['runtime_early_copy']['batches_incomplete_at_consumer_submission'], 2)
        self.assertEqual(counters['present_produced']['packet_bytes'], 1024)
        self.assertEqual(counters['present_received']['packet_bytes'], 2048)
        self.assertEqual(whole['host_elapsed']['twin_refresh_processing'],
                         {'intervals': 2, 'sum_ms': 8, 'union_ms': 6})
        self.assertEqual(whole['host_elapsed']['async_submit_callback_to_completion']['sum_ms'], 4)
        self.assertEqual(whole['host_elapsed']['mapped_readback_handler']['sum_ms'], 2)
        self.assertEqual(segment['decoded_frames'], 0)
        self.assertIsNone(segment['logical_counters']['runtime_early_copy']['byte_rates']
                          ['copy_bytes']['bytes_per_decoded_frame'])
        self.assertEqual(segment['host_elapsed']['present_submit_to_fence']['sum_ms'], 3)
        self.assertNotIn('present_produced', segment['logical_counters'])

    def test_transfer_report_survives_missing_or_truncated_optional_metal_stream(self):
        self.write('renderer-2.rnp', row(32, 0, 10))
        missing = self.result()['windows'][0]['memory_transfer_and_host_sync']
        self.assertEqual(missing['decoded_frames'], 0)
        self.assertEqual(missing['logical_counters'], {})
        self.assertFalse(missing['metal_transfer_trace_available'])
        self.write('metal-3.rnp', row(49, 1, 2, 1, 1, 100, 1), row(63, 2, 3))
        truncated = self.result()['windows'][0]['memory_transfer_and_host_sync']
        self.assertEqual(truncated, missing)

    def test_transfer_clock_keeps_paired_samples_and_drain_intervals_separate(self):
        self.write('host-1.rnp', row(1, 0, 1), row(1, 19, 20))
        self.write('renderer-2.rnp',
                   row(81, 0, 0, 2),
                   row(80, 2, 5, 9, 256, 148, 296),
                   row(80, 7, 8, 18, 512, 296, 148),
                   row(81, 0, 10, 2, 2, 1, 1),
                   row(80, 10, 11, 23, 100, 50, 80),
                   row(80, 11, 12, 23, 100, 50, 80),
                   row(80, 13, 14, 0, 100, 50, 80),
                   row(80, 16, 15, 54, 100, 50, 80),
                   row(81, 10, 20, 2, 5, 2, 1),
                   row(80, 21, 25, 33, 99, 50, 80), row(81, 22, 23, 2, 1))
        result = self.result((.004, .012))
        self.assertEqual(result['measured_s'], .02)
        self.assertEqual(result['renderer_transfer_clock_invalid_rows'], 2)
        whole, segment = [window['transfer_clock'] for window in result['windows']]
        self.assertEqual(whole['paired_samples'], 2)
        self.assertEqual(whole['sampled_logical_batch_bytes'], 768)
        self.assertEqual(whole['malformed_sample_rows'], 2)
        self.assertEqual(whole['duplicate_timeline_rows'], 2)
        self.assertEqual(whole['gpu_control']['median_ms'], .000222)
        self.assertEqual(whole['gpu_gate_bracket']['median_ms'], .000222)
        self.assertEqual(whole['gpu_bracket_minus_control']['sum_ms'], 0)
        self.assertEqual(whole['gpu_bracket_minus_control']['p95_ms'], .000133)
        self.assertEqual(whole['cpu_copy_to_main_submit_spacing']['median_ms'], 2)
        self.assertEqual(whole['drain_coverage']['coverage_pct'], 100)
        self.assertEqual(whole['drain_coverage']['by_lane']['beside'], {
            'complete_status_rows': 3, 'samples_emitted_by_drain': 7,
            'runtime_selected_samples_dropped': 3, 'renderer_samples_rejected': 2,
        })
        self.assertEqual(segment['paired_samples'], 2)
        self.assertEqual(segment['duplicate_timeline_rows'], 1)
        self.assertEqual(segment['drain_coverage']['partial_intervals_excluded'], 2)
        self.assertEqual(segment['drain_coverage']['by_lane'], {})

    def test_pipeline_executable_statistics_are_numeric_run_level_and_deduplicated(self):
        self.write('host-1.rnp', row(1, 0, 1), row(1, 9, 10))
        compute, linked = 1 << 32, 3 << 32
        additional = [
            (13, 'subgroups_per_simd'), (14, 'valu_instructions'), (15, 'salu_instructions'),
            (16, 'vmem_instructions'), (17, 'smem_instructions'), (18, 'branches'), (19, 'copies'),
            (20, 'vmem_clauses'), (21, 'smem_clauses'), (22, 'pre_sched_sgprs'),
            (23, 'pre_sched_vgprs'), (24, 'compiler_latency'), (25, 'compiler_inverse_throughput'),
        ]
        self.write('renderer-2.rnp',
                   row(82, 100, 100, 0, 1, 3, 4), row(82, 100, 100, 1, 0, 1, 2),
                   row(82, 100, 100, 2, 5, 6, 7), row(82, 100, 100, 3, 10, 2),
                   row(84, 100, 100, 777, compute, 1, 120),   # metadata arrival may follow a stat
                   row(83, 100, 100, 777, compute, 32, 32),
                   row(84, 100, 100, 777, compute, 10, 7),
                   row(84, 100, 100, 777, compute, 5, 0),
                   row(84, 100, 100, 777, compute, 8, 0),
                   *(row(84, 100, 100, 777, compute, code, code) for code, _ in additional),
                   row(84, 100, 100, 777, compute, 4, 15),
                   row(84, 100, 100, 777, compute, 4, 16),
                   row(83, 100, 100, 777, compute | 1, 32, 32),
                   row(84, 100, 100, 777, compute | 1, 1, 200),
                   row(84, 100, 100, 777, compute | 1, 5, 2),
                   row(84, 100, 100, 777, compute | 1, 8, 32),
                   *(row(84, 100, 100, 777, compute | 1, code, code * 2) for code, _ in additional),
                   row(83, 100, 100, 12, linked, 17, 16),
                   row(84, 100, 100, 12, linked, 2, 4096),
                   row(83, 100, 100, 999, compute, 32, 32),
                   row(83, 100, 100, 999, compute, 32, 32),
                   row(84, 100, 100, 999, compute, 1, 1000),
                   row(84, 100, 100, 1000, compute, 1, 2000),
                   row(84, 100, 102, 12, linked, 3, 100),
                   row(84, 100, 100, 12, linked, 35, 100))
        result = self.result()
        self.assertEqual(result['measured_s'], .01)
        self.assertNotIn('renderer_pipeline_executable_statistics', result['windows'][0])
        measured = result['renderer_pipeline_executable_statistics']
        self.assertTrue(measured['observed'])
        self.assertEqual(measured['status']['successful_finals'], 10)
        self.assertEqual(measured['status']['negotiation_reason'], 2)
        self.assertEqual(measured['status']['capture_creation_fallbacks'], 7)
        self.assertFalse(measured['status_executable_count_matches'])
        self.assertEqual(measured['integrity'], {
            'duplicate_stat_rows': 1, 'duplicate_executable_metadata_rows': 1,
            'invalid_source_or_timestamp_rows': 1, 'invalid_stat_code_rows': 1,
            'stat_entries_without_unique_executable': 2,
        })
        compute_group, linked_group = measured['groups']
        self.assertEqual((compute_group['stage_mask'], compute_group['pipelines'],
                          compute_group['executables']), (32, 1, 2))
        self.assertEqual(compute_group['stats']['instructions'],
                         dict(count=2, nonzero_count=2, sum=320, min=120, median=160, p95=200, max=200))
        for code, name in additional:
            metric = compute_group['stats'][name]
            self.assertEqual((metric['count'], metric['nonzero_count'], metric['sum']), (2, 2, 3 * code))
        for name, total in (('spilled_scalar_registers', 2), ('scratch_bytes_per_wave', 32)):
            metric = compute_group['stats'][name]
            self.assertEqual((metric['count'], metric['nonzero_count'], metric['sum']), (2, 1, total))
        self.assertEqual(compute_group['stats']['registers_per_thread']['median'], 7)
        self.assertNotIn('vector_registers', compute_group['stats'])
        self.assertEqual(linked_group['stats']['code_bytes']['median'], 4096)
        self.assertNotIn('777', json.dumps(measured))

    def test_disassembly_reports_availability_and_only_complete_native_instruction_counts(self):
        self.write('host-1.rnp', row(1, 0, 1), row(1, 9, 10))
        compute, linked = 1 << 32, 3 << 32
        complete_counts = [5, 2, 0, 1, 1, 0, 1, 0, 0]
        self.write('renderer-2.rnp',
                   row(82, 100, 100, 4, 1),
                   *(row(83, 100, 100, i, compute, 32, 32) for i in range(101, 107)),
                   row(83, 100, 100, 201, linked, 17, 16),
                   row(85, 100, 100, 101, compute, 0, 5),
                   *(row(84, 100, 100, 101, compute, code, value)
                     for code, value in enumerate(complete_counts, 26)),
                   row(85, 100, 100, 102, compute, 6, 0),
                   row(85, 100, 100, 103, compute, 1, 0),
                   row(85, 100, 100, 104, compute, 0, 5),
                   *(row(84, 100, 100, 104, compute, code, value)
                     for code, value in enumerate(complete_counts[:-1], 26)),
                   row(85, 100, 100, 105, compute, 3, 0),
                   row(84, 100, 100, 105, compute, 26, 1),
                   row(85, 100, 100, 201, linked, 4, 0),
                   row(85, 100, 100, 998, compute, 2, 0))
        result = self.result()
        self.assertEqual(result['measured_s'], .01)
        report = result['renderer_pipeline_executable_statistics']
        self.assertTrue(report['native_disassembly_observed'])
        self.assertEqual(report['status']['implausible_driver_local_memory_values_dropped'], 1)
        self.assertEqual(report['integrity']['disassembly_status_without_unique_executable'], 1)
        compute_group, linked_group = report['groups']
        self.assertEqual(compute_group['stats'], {})
        native = compute_group['native_disassembly']
        self.assertEqual(native['outcomes'], {
            'complete': 1, 'truncated': 1, 'no_recognized_native_text': 1,
            'invalid_or_incomplete_counts': 1, 'unexpected_counts_for_unavailable_text': 1,
            'missing_status': 1,
        })
        self.assertEqual(native['categories']['instruction_lines']['sum'], 5)
        self.assertEqual(native['categories']['vector_alu']['sum'], 2)
        self.assertEqual(native['categories']['scalar_alu']['count'], 1)
        self.assertEqual(native['categories']['scalar_alu']['nonzero_count'], 0)
        self.assertEqual(linked_group['native_disassembly'],
                         {'outcomes': {'graphics_link_not_attempted': 1}, 'categories': {}})

    def test_submit_return_gap_and_segment(self):
        self.write('host-1.rnp', row(1, 0, 1), row(2, 5, 6), row(1, 29, 30))
        self.write('renderer-2.rnp',
                   row(36, 0, 8, c=1), row(48, 1, 7, a=1 << 16), row(48, 6, 8, a=(1 << 16) | 1),
                   row(30, 8, 11), row(36, 12, 24, c=2, d=T + 17 * MS),
                   row(48, 20, 25, a=2 << 16))
        (self.run_dir / 'benchmark.json').write_text(json.dumps({'offset_s': .003, 'summary': {'duration_s': .024}}))
        whole, segment = self.result((.006, .018))['windows']
        self.assertEqual(whole['calibrated_coverage_pct'], 41.6667)
        self.assertEqual(whole['uncovered_ms'], 14)
        gap = whole['uncovered_gap_phases']
        self.assertEqual(gap['bracketed']['over_1_ms']['ms'], 12)
        self.assertEqual(gap['before_commit']['over_1_ms']['ms'], 4)
        self.assertEqual(gap['before_commit']['over_1_ms']['overlap_ms']['encode'], 3)
        self.assertEqual(gap['commit_to_submit_return']['over_1_ms']['ms'], 5)
        self.assertEqual(gap['after_submit_return']['over_1_ms']['ms'], 3)
        self.assertEqual(segment['uncovered_gap_phases']['before_commit']['over_1_ms']['ms'], 3)
        self.assertEqual(segment['uncovered_gap_phases']['bracketed']['over_1_ms']['ms'], 11)

    def test_old_missing_and_out_of_order_commit_stamps(self):
        self.write('renderer-2.rnp', row(48, 1, 2, a=1 << 16),
                   row(36, 3, 10, c=2), row(48, 6, 7, a=2 << 16),
                   row(48, 9, 10, a=3 << 16),
                   row(36, 15, 17, c=4), row(48, 12, 13, a=4 << 16))
        phases = self.result()['windows'][0]['uncovered_gap_phases']
        self.assertEqual(phases['no_submit_return_stamp']['over_1_ms']['ms'], 3)
        self.assertEqual(phases['unmatched']['over_1_ms']['ms'], 2)
        self.assertEqual(phases['commit_after_gpu_start']['over_1_ms']['ms'], 2)

    def test_fifo_matching_requires_size_and_timestamp_agreement(self):
        self.write('transport-1.rnp', row(20, 0, 11, 27, 24, 1, MS), row(20, 1, 12, 28, 32, 1, MS))
        prefix = (row(30, 1, 3), row(23, 0, 4, 27, 24, 1), row(24, 4, 5, 27, 24, 1),
                  row(21, 5, 7, 27, 24, 1), row(23, 7, 8, 28, 32, 1), row(24, 8, 9, 28, 32, 1))
        self.write('renderer-2.rnp', *prefix, row(21, 9, 10, 28, 32, 1))
        result = self.result()
        self.assertEqual(result['allocation_matched_calls'], 2)
        op27 = result['windows'][0]['allocations_by_opcode'][27]
        self.assertEqual(op27['phase_ms']['handler_envelope']['sum'], 2)
        self.assertEqual(op27['phase_ms']['after_handler']['sum'], 4)
        self.assertEqual(op27['before_first_byte_with_encode_ms']['union'], 2)
        self.write('renderer-2.rnp', *prefix, row(21, 9, 10, 28, 64, 1))
        self.assertEqual(self.result()['allocation_matched_calls'], 0)

    def test_prefetched_request_splits_payload_queue_and_worker(self):
        self.write('transport-1.rnp', row(20, 1, 15, 27, 24, 1, MS))
        self.write('renderer-2.rnp',
                   row(23, 0, 1, 12, 88, 2), row(24, 1, 2, 12, 88, 2),
                   row(64, 2, 2, 12, 88, 2, 1),
                   row(30, 2, 6), row(21, 2, 8, 12, 88, 2),
                   row(23, 2, 3, 27, 24, 1), row(24, 3, 4, 27, 24, 1),
                   row(64, 5, 8, 27, 24, 1, 1),
                   row(21, 8, 12, 27, 24, 1))
        result = self.result()
        self.assertTrue(result['renderer_intake_fifo_valid'])
        self.assertEqual(result['renderer_intake_queue_rows'], 2)
        self.assertEqual(result['allocation_matched_calls'], 1)
        window = result['windows'][0]
        request = window['renderer_requests_by_opcode'][27]
        self.assertEqual(request['queue_depth_max'], 1)
        self.assertEqual(request['phase_ms']['receiver_queue_wait']['sum'], 3)
        self.assertEqual(request['phase_ms']['payload_read']['sum'], 1)
        self.assertEqual(request['phase_ms']['read_to_enqueue']['sum'], 1)
        self.assertEqual(request['phase_ms']['handler_other']['sum'], 4)
        self.assertEqual(window['renderer_requests_by_opcode'][12]['phase_ms']['encode']['sum'], 4)
        allocation = window['allocations_by_opcode'][27]['phase_ms']
        self.assertEqual(allocation['payload_and_pre_handler']['sum'], 5)
        self.assertEqual(allocation['receiver_queue_wait']['sum'], 3)

    def test_intake_fifo_refuses_swapped_ready_times_and_mismatched_metadata(self):
        def request(read, ready, work, mode):
            return (row(23, read, read + 1, 12, 88, 2),
                    row(24, read + 1, read + 2, 12, 88, 2),
                    row(64, ready, work, 12, 88, mode, 1),
                    row(21, work, work + 1, 12, 88, 2))

        first = request(0, 7, 8, 2)
        for second in (request(2, 4, 9, 2), request(2, 8, 9, 1)):
            self.write('renderer-2.rnp', *first, *second)
            result = self.result()
            self.assertFalse(result['renderer_intake_fifo_valid'])
            self.assertEqual(result['windows'][0]['renderer_requests_by_opcode'], {})

    def test_handshake_can_run_inline_before_prefetch(self):
        handshake = (row(23, 0, 1, 1, 0, 0), row(24, 1, 2, 1, 0, 0),
                     row(21, 2, 3, 1, 0, 0))
        request = (row(23, 3, 4, 27, 24, 1), row(24, 4, 5, 27, 24, 1),
                   row(65, 4, 6, 28, 64, 123, 1), row(64, 5, 7, 27, 24, 1, 1),
                   row(21, 7, 9, 27, 24, 1))
        self.write('transport-1.rnp', row(20, 2, 10, 27, 24, 1, MS))
        self.write('renderer-2.rnp', *handshake, *request)
        result = self.result()
        self.assertTrue(result['renderer_intake_fifo_valid'])
        self.assertEqual(result['allocation_matched_calls'], 1)
        preflight = result['windows'][0]['heap_texture_preflight']
        self.assertEqual(preflight, dict(started=1, valid_started=1, invalid_started=0,
                                         sum_ms=2, union_ms=2))
        self.write('renderer-2.rnp', *handshake, *request,
                   row(23, 7, 8, 27, 24, 1), row(24, 8, 9, 27, 24, 1),
                   row(21, 9, 10, 27, 24, 1))
        self.assertFalse(self.result()['renderer_intake_fifo_valid'])

    def test_inline_trace_has_no_fifo_depth(self):
        self.write('renderer-2.rnp', row(23, 0, 1, 12, 88, 2),
                   row(24, 1, 2, 12, 88, 2), row(21, 2, 4, 12, 88, 2))
        result = self.result()
        self.assertIsNone(result['renderer_intake_fifo_valid'])
        self.assertEqual(result['renderer_intake_queue_rows'], 0)
        request = result['windows'][0]['renderer_requests_by_opcode'][12]
        self.assertIsNone(request['queue_depth_max'])
        self.assertEqual(request['phase_ms']['receiver_queue_wait']['sum'], 0)

    def test_gpu_work_mix_joins_sparse_serials_and_refuses_missing_commit(self):
        def work(at, draws, dispatches, passes, wire_mode=2):
            count = draws + dispatches + passes + 10
            size = count * 88
            return (row(30, at + 1, at + 2, count, size, 2),
                    row(37, at + 1, at + 2, draws, dispatches, passes, count),
                    row(21, at, at + 4, 12, size, wire_mode))

        first, missing, last = work(0, 4, 0, 1, wire_mode=1), work(5, 2, 1, 1), work(10, 0, 65, 0)
        short_gpu = ROW.pack(48, T + 20 * MS, T + 20 * MS + 30_000, 700 << 16, 0, 0, 0, 0)
        self.write('renderer-2.rnp', *first, *missing, *last,
                   short_gpu, row(36, 13, 23, c=700),
                   row(36, 3, 10, c=23), row(48, 6, 8, a=23 << 16))
        whole, segment = self.result((.018, .022))['windows']
        mix = whole['gpu_work_mix']
        self.assertEqual(mix['rejected_by_request_start'], {'missing_or_ambiguous_commit': 1})
        self.assertEqual(mix['groups']['total'], dict(count=2, gpu_sum_ms=2.03, encode_sum_ms=2))
        self.assertEqual(mix['groups']['draw_only'], dict(count=1, gpu_sum_ms=2, encode_sum_ms=1))
        dispatch = dict(count=1, gpu_sum_ms=.03, encode_sum_ms=1)
        for group in ('dispatch_only', 'at_least_64_dispatches', 'gpu_under_50_us'):
            self.assertEqual(mix['groups'][group], dispatch)
        self.assertEqual(segment['gpu_work_mix']['groups']['total'],
                         dict(count=1, gpu_sum_ms=.03, encode_sum_ms=0))

    def test_gpu_work_mix_refuses_duplicate_split_and_wrong_workload(self):
        def work(at, shape_count=10):
            return (row(30, at + 1, at + 2, 10, 880, 2),
                    row(37, at + 1, at + 2, 0, 0, 1, shape_count),
                    row(21, at, at + 4, 12, 880, 2))

        self.write('renderer-2.rnp', *work(0), *work(5), *work(10, shape_count=11),
                   row(36, 3, 9, c=100), row(48, 6, 7, a=100 << 16),
                   row(48, 6, 7, a=100 << 16),
                   row(36, 8, 15, c=200), row(48, 10, 11, a=200 << 16),
                   row(46, 8, 15, a=200 << 16),
                   row(36, 13, 20, c=300), row(48, 16, 17, a=300 << 16))
        mix = self.result()['windows'][0]['gpu_work_mix']
        self.assertEqual(mix['groups']['total']['count'], 0)
        self.assertEqual(mix['rejected_by_request_start'], {
            'missing_or_ambiguous_gpu_span': 1, 'diagnostic_split': 1,
            'encode_shape_does_not_match_request': 1,
        })

    def test_inplace_ranges_crossings_and_separate_whole_duration_cohorts(self):
        def work(at, serial, gpu_start, gpu_end):
            return (row(30, at + 1, at + 2, 80, 7040, 2),
                    row(37, at + 1, at + 2, 2, 64, 1, 80),
                    row(21, at, at + 4, 12, 7040, 2),
                    row(36, at + 3, gpu_end + 1, c=serial),
                    row(48, gpu_start, gpu_end, a=serial << 16))

        def marked(serial, ordinal, kind, gpu_start, gpu_end, start_segment, end_segment,
                   draws, dispatches, total, hazards):
            packed = kind << 16 | ordinal
            return (row(70, 20, 20, serial, packed, draws, dispatches),
                    row(71, 20, 20, serial, packed, gpu_start * MS, gpu_end * MS),
                    row(72, 20, 20, serial, packed, total, start_segment << 32 | end_segment),
                    row(73, 20, 20, serial, packed, hazards, 0),
                    row(74, 20, 20, serial, packed, 0, 0))

        serial, skipped, refused, no_marker = 19, 1000, 3007, 6400
        self.write('renderer-2.rnp',
                   *work(0, serial, 5, 15), *work(5, skipped, 15, 18),
                   *work(10, refused, 18, 19), *work(15, no_marker, 19, 21),
                   *marked(serial, 2, 2, 4, 5, 1, 1, 2, 0, 0, 0),
                   row(75, 20, 20, serial, 0, 64, 3),
                   *marked(serial, 0, 4, 0, 2, 0, 0, 0, 32, 4, 2),
                   *marked(serial, 1, 1, 2, 4, 0, 1, 0, 32, 3, 1),
                   row(76, 20, 20, serial, 15_000, 35_000, 1),
                   row(77, 20, 20, serial, 2, 1, 4),
                   row(75, 20, 20, skipped, 2, 64),
                   row(75, 20, 20, refused, 5, 64, 1),
                   row(76, 20, 20, refused, 30_000, 20_000, 1))
        whole, segment = self.result((.006, .020))['windows']
        sample = whole['inplace_gpu_ranges']
        self.assertEqual(sample['outcomes'], dict(complete=1, stride_skip=1,
                                                 required_mark_refused=1, no_sample_row=1))
        self.assertEqual(sample['ranges_by_kind']['compute_chunk']['gpu_sum_ms'], 2)
        self.assertEqual(sample['ranges_by_kind']['compute_chunk']['dispatch_hazard_barriers'], 2)
        self.assertEqual(sample['ranges_by_kind']['cross_segment']['gpu_sum_ms'], 2)
        self.assertEqual(sample['ranges_by_kind']['render']['draws'], 2)
        self.assertEqual(sample['coverage']['coalesced_optional_marks'], 2)
        self.assertEqual(sample['coverage']['omitted_required_marks'], 1)
        self.assertEqual(sample['coverage']['unrepresented_dispatches'], 0)
        self.assertEqual(sample['ranges_by_ordinal'][1]['kind'], 'compute')
        self.assertTrue(sample['ranges_by_ordinal'][1]['cross_segment'])
        durations = sample['whole_gpu_at_least_64_dispatches']
        self.assertEqual(durations['sampled']['sum_ms'], 10)
        self.assertEqual(durations['unsampled']['sum_ms'], 5)
        self.assertEqual(durations['sample_failed']['sum_ms'], 1)
        pairs = sample['dispatch_barrier_pairs']
        self.assertEqual(pairs['control']['median_ms'], .015)
        self.assertEqual(pairs['bracket']['median_ms'], .035)
        self.assertEqual(pairs['bracket_minus_control']['p95_ms'], .02)
        self.assertEqual(pairs['excluded_with_sample'], 1)
        self.assertEqual(segment['inplace_gpu_ranges']['ranges_by_kind'], {})

    def test_inplace_rejects_missing_range_rows_and_nonmonotone_bounds(self):
        serial = 507
        submission = (row(30, 0, 1, 80, 7040, 2), row(37, 0, 1, 0, 64, 0, 80),
                      row(21, 0, 4, 12, 7040, 2), row(36, 3, 9, c=serial),
                      row(48, 5, 8, a=serial << 16))
        key = 1 << 16
        marks = (row(70, 9, 9, serial, key, 0, 64),
                 row(72, 9, 9, serial, key, 0, 0),
                 row(73, 9, 9, serial, key), row(74, 9, 9, serial, key),
                 row(75, 9, 9, serial, 0, 64, 1), row(77, 9, 9, serial, 0, 0, 2),
                 row(76, 9, 9, serial, 1, 2, 1))
        for extra in ((), (row(71, 9, 9, serial, key, 200, 100),)):
            self.write('renderer-2.rnp', *submission, *marks, *extra)
            sample = self.result()['windows'][0]['inplace_gpu_ranges']
            self.assertEqual(sample['outcomes'], {'invalid_sample_rows': 1})
            self.assertEqual(sample['ranges_by_kind'], {})
            self.assertEqual(sample['whole_gpu_at_least_64_dispatches']['sample_failed']['sum_ms'], 3)
            self.assertEqual(sample['dispatch_barrier_pairs']['control']['count'], 0)

    def test_inplace_reports_reordered_ranges_without_work_or_barrier_attribution(self):
        serial = 907

        def marked(ordinal, kind, start, end, first_segment, last_segment, draws, dispatches):
            packed = kind << 16 | ordinal
            barrier_total, hazards, blit = (0, 0, 0) if kind == 5 else (4, 3, 1)
            return (
                row(70, 10, 10, serial, packed, draws, dispatches),
                row(71, 10, 10, serial, packed, start * MS, end * MS),
                row(72, 10, 10, serial, packed, barrier_total, first_segment << 32 | last_segment),
                row(73, 10, 10, serial, packed, hazards, 0),
                row(74, 10, 10, serial, packed, 0, blit),
            )

        self.write('renderer-2.rnp',
                   row(30, 0, 1, 80, 7040, 2),
                   row(37, 0, 1, 2, 64, 1, 80), row(21, 0, 4, 12, 7040, 2),
                   row(36, 3, 10, c=serial), row(48, 5, 9, a=serial << 16),
                   *marked(0, 5, 0, 1, 0, 0, 0, 32),
                   *marked(1, 5, 1, 2, 0, 1, 0, 32),
                   *marked(2, 2, 2, 3, 1, 1, 2, 0),
                   row(75, 10, 10, serial, 0, 64, 3),
                   row(77, 10, 10, serial, 0, 1, 4))
        sample = self.result()['windows'][0]['inplace_gpu_ranges']
        unknown = {'range_count': 1, 'gpu_sum_ms': 1}
        self.assertEqual(sample['outcomes'], {'complete': 1})
        self.assertEqual(sample['ranges_by_kind']['reordered'], unknown)
        self.assertEqual(sample['ranges_by_kind']['reordered_cross_segment'], unknown)
        self.assertNotIn('compute', sample['ranges_by_kind'])
        self.assertEqual(sample['ranges_by_kind']['render']['barriers'], 4)
        self.assertEqual(sample['ranges_by_ordinal'][1],
                         {'ordinal': 1, 'kind': 'reordered', 'cross_segment': True, **unknown})
        self.assertEqual(sample['coverage']['cross_segment_ranges'], 1)
        self.assertEqual(sample['coverage']['reordered_ranges'], 2)
        self.assertEqual(sample['coverage']['reordered_cross_segment_ranges'], 1)

    def test_inplace_barrier_pairs_keep_nanoseconds_and_signed_differences(self):
        window = InplaceWindow()
        key = 1 << 16
        for control, bracket in [(148, 296), (296, 148), (148, 147)]:
            sample = inplace_sample([
                (70, key, 0, 64), (71, key, 0, 900),
                (72, key, 1, 0), (73, key, 1, 0), (74, key, 0, 0),
                (75, 0, 64, 1), (76, control, bracket, 1), (77, 0, 0, 2),
            ], 0, 64)
            window.add(sample, 0, 64, 1000)
        pairs = window.report()['dispatch_barrier_pairs']
        self.assertEqual(pairs['control'], dict(count=3, sum_ms=.000592,
                                                median_ms=.000148, p95_ms=.000281))
        self.assertEqual(pairs['bracket'], dict(count=3, sum_ms=.000591,
                                                median_ms=.000148, p95_ms=.000281))
        self.assertEqual(pairs['bracket_minus_control'],
                         dict(count=3, sum_ms=-.000001, median_ms=-.000001, p95_ms=.000133))

    def test_inplace_tail_unavailable_retains_only_unattributed_prefix_coverage(self):
        window = InplaceWindow()
        key = 1 << 16
        prefix = [
            (70, key, 0, 10), (71, key, 0, 250_000),
            (72, key, 1, 0), (73, key, 1, 0), (74, key, 0, 0),
            (75, 9, 64, 1), (76, 148, 296, 1), (77, 2, 0, 2),
        ]
        for rows, duration in ((prefix, 1_000_000), ([(75, 9, 64, 0)], 2_000_000),
                               (prefix[:-1], 3_000_000)):
            window.add(inplace_sample(rows, 0, 64), 0, 64, duration)
        report = window.report()
        self.assertEqual(report['outcomes'], {'tail_unavailable': 2, 'invalid_sample_rows': 1})
        self.assertEqual(report['incomplete_prefix'], {
            'with_ranges': 1, 'without_ranges': 1, 'range_count': 1, 'span_sum_ms': .25,
            'cross_segment_ranges': 0, 'reordered_ranges': 0, 'accepted_marks': 2,
            'coalesced_optional_marks': 2,
        })
        self.assertEqual(report['ranges_by_kind'], {})
        self.assertEqual(report['dispatch_barrier_pairs']['control']['count'], 0)
        self.assertEqual(report['dispatch_barrier_pairs']['excluded_with_sample'], 2)
        cohorts = report['whole_gpu_at_least_64_dispatches']
        self.assertEqual(cohorts['sampled']['count'], 0)
        self.assertEqual(cohorts['incomplete_prefix']['sum_ms'], 3)
        self.assertEqual(cohorts['sample_failed']['sum_ms'], 3)

    def test_incomplete_trace_and_out_of_range_window_are_refused(self):
        self.write('host-1.rnp', row(1, 0, 15))
        with self.assertRaisesRegex(TraceError, 'outside'):
            self.result((0, .02))
        marker = self.run_dir / 'raw' / 'renderer-2.rnp-incomplete'
        marker.touch()
        with self.assertRaisesRegex(TraceError, 'did not finish'):
            self.result()
        marker.unlink()
        self.write('renderer-2.rnp', row(63, 0, 1))
        with self.assertRaisesRegex(TraceError, 'truncation'):
            self.result()


if __name__ == '__main__':
    unittest.main()
