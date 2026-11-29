#!/usr/bin/env python3
"""Run clone-only long soaks; keep all campaign details in ignored private output."""
import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mission_smoke import SANITIZER, private_output
from playthrough import discover, positive, private_game


def validate_metrics(metrics, expected_ids, ticks, private_data):
    if (not isinstance(metrics, list) or any(not isinstance(row, dict) for row in metrics) or
            len(metrics) != len(expected_ids) or
            [m.get('case') for m in metrics] != list(expected_ids)):
        raise ValueError('incomplete or duplicate soak cases')
    for row in metrics:
        if (row.get('schema') != 1 or row.get('private_data') is not private_data or
                type(row.get('ticks')) is not int or row['ticks'] != ticks or
                row.get('replayed_ticks') != ticks or row.get('ai_ticks') != ticks):
            raise ValueError('incomplete soak horizon, AI activity or replay')
        times = [row.get(key) for key in ('mean_ms', 'p50_ms', 'p95_ms', 'p99_ms', 'max_ms')]
        if any(type(value) not in (float, int) or not math.isfinite(value) or value < 0 for value in times):
            raise ValueError('invalid soak timing')
        if times[1:] != sorted(times[1:]) or times[0] > times[-1]:
            raise ValueError('unordered soak timing')


def launch(command, directory, timeout, env):
    directory.mkdir(parents=True, exist_ok=True)
    started = time.perf_counter()
    row = dict(command=command, returncode=None, status='failed')
    with (directory / 'stdout.log').open('wb') as stdout, (directory / 'stderr.log').open('wb') as stderr:
        try:
            process = subprocess.run(['timeout', '-s', 'KILL', str(timeout), 'unshare', '-rn', *command],
                                     cwd=directory, env=env, stdout=stdout, stderr=stderr,
                                     timeout=timeout + 10)
            row['returncode'] = process.returncode
        except (OSError, subprocess.TimeoutExpired) as error:
            row['error'] = str(error)
    row['wall_seconds'] = time.perf_counter() - started
    logs = [(directory / name).read_text(encoding='utf-8', errors='replace')
            for name in ('stdout.log', 'stderr.log')]
    row['sanitizer_findings'] = [line for log in logs for line in log.splitlines() if SANITIZER.search(line)]
    if row['returncode'] == 0 and not row['sanitizer_findings']:
        row['status'] = 'passed'
    (directory / 'process.json').write_text(json.dumps(row, indent=2) + '\n', encoding='utf-8')
    return row


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, required=True)
    parser.add_argument('--game', type=Path, required=True)
    parser.add_argument('--ticks', type=positive, default=20000)
    parser.add_argument('--skirmish-ticks', type=positive, default=60000)
    parser.add_argument('--timeout', type=positive, default=21600, help='hard wall seconds per process')
    parser.add_argument('--jobs', type=positive, default=1, help='parallel workloads; use 1 for timing comparisons')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args(argv)
    try:
        if sys.platform != 'linux' or not all(shutil.which(tool) for tool in ('unshare', 'timeout')):
            raise ValueError('private soaks require Linux unshare and timeout')
        build, source = args.build.resolve(), args.game.resolve()
        probe, skirmish = build / 'test_soak', build / 'test_ai'
        for executable in (probe, skirmish):
            if not executable.is_file():
                raise ValueError(f'missing executable: {executable}')
        output = private_output(args.output)
        if any(output.is_relative_to(path) or path.is_relative_to(output) for path in (source, probe, skirmish)):
            raise ValueError('output overlaps inputs')
        maps, missions = discover(source)
        if set(range(1, 16)) - missions.keys():
            raise ValueError('the full fifteen-mission campaign is required')
        output.mkdir(parents=True, exist_ok=False)
        # Pin the binaries for the whole sweep, even if another terminal rebuilds.
        binaries = output / 'binaries'
        binaries.mkdir()
        shutil.copy2(probe, binaries / probe.name)
        shutil.copy2(skirmish, binaries / skirmish.name)
        probe, skirmish = binaries / probe.name, binaries / skirmish.name
        env = {key: value for key, value in os.environ.items() if not key.startswith('RT_')}
        env.update(SDL_VIDEODRIVER='dummy', SDL_AUDIODRIVER='dummy', AZTEC_USER_DIR=str(output / 'profile'))
        report = dict(schema=1, ticks_requested=args.ticks, skirmish_ticks_requested=args.skirmish_ticks,
                      binaries={p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in (probe, skirmish)},
                      sanitizer_options={key: env.get(key) for key in ('ASAN_OPTIONS', 'UBSAN_OPTIONS', 'LSAN_OPTIONS')},
                      cases=[])

        def collect(name, command, expected_ids, expected_ticks):
            case_env = dict(env, AZTEC_USER_DIR=str(output / name / 'profile'))
            row = launch(command, output / name, args.timeout, case_env)
            row['name'] = name
            if expected_ids:
                try:
                    metrics = [json.loads(line) for line in (output / name / 'stdout.log').read_text().splitlines()]
                    validate_metrics(metrics, expected_ids, expected_ticks, name != 'synthetic')
                    row['metrics'] = metrics
                except (OSError, ValueError, KeyError, TypeError) as error:
                    row.update(status='failed', report_error=str(error))
            else:
                text = (output / name / 'stdout.log').read_text(encoding='utf-8', errors='replace')
                match = re.search(r'Skirmish timing: (\d+) ticks, mean ([\d.]+) ms, max ([\d.]+) ms', text)
                if not match or int(match[1]) != expected_ticks or f'Sustained skirmish: {expected_ticks} ticks,' not in text:
                    row.update(status='failed', report_error='incomplete skirmish horizon')
                else:
                    row['metrics'] = [dict(ticks=expected_ticks, replayed_ticks=expected_ticks,
                                           mean_ms=float(match[2]), max_ms=float(match[3]))]
            return row

        def record(row):
            report['cases'].append(row)
            campaign = [case['metrics'][0] for case in report['cases']
                        if case['name'].startswith('mission_') and case['status'] == 'passed']
            completed = sum(case['ticks'] for case in campaign)
            report['campaign_summary'] = dict(passed=len(campaign), forward_ticks=completed,
                                               replayed_ticks=sum(case['replayed_ticks'] for case in campaign))
            if campaign:
                slowest = max(campaign, key=lambda case: case['mean_ms'])
                report['campaign_summary'].update(
                    mean_ms=sum(case['mean_ms'] * case['ticks'] for case in campaign) / completed,
                    worst_p99_ms=max(case['p99_ms'] for case in campaign),
                    max_ms=max(case['max_ms'] for case in campaign),
                    slowest_mission=slowest['case'], slowest_mean_ms=slowest['mean_ms'])
            (output / 'report.json').write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
            print(f'{row["name"]}: {row["status"]}', flush=True)

        # The fifteen invented controls are a short supplement to the campaign
        # workload and the separate long sustained-opposition fixture.
        control_ticks = min(args.ticks, 240)
        record(collect('synthetic', [str(probe), '--ticks', str(control_ticks)], range(1, 16), control_ticks))
        report['jobs'] = args.jobs
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            futures = [pool.submit(collect, 'skirmish', [str(skirmish), '--soak', str(args.skirmish_ticks)],
                                   [], args.skirmish_ticks)]
            for mission in range(1, 16):
                directory = output / f'mission_{mission}'
                directory.mkdir()
                game = directory / 'game'
                private_game(source, maps, game)
                futures.append(pool.submit(collect, f'mission_{mission}',
                                           [str(probe), '--ticks', str(args.ticks), '--game', str(game),
                                            '--mission', str(mission), '--hashes', str(directory / 'ticks.txt')],
                                           [mission], args.ticks))
            for future in as_completed(futures):
                record(future.result())
        passed = sum(row['status'] == 'passed' for row in report['cases'])
        print(f'Soak processes: {passed}/{len(report["cases"])} passed. Private report: {output / "report.json"}')
        return int(passed != len(report['cases']))
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f'soak: {error}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main())
