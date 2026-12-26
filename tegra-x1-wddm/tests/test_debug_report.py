#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the real resident report/cache helpers with interrupted publication.

Only WDK scalar types and interlocked primitives are replaced for the host.
The registered DDI and actual trace publishers also have ARM64 WDK controls.
"""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
wdk = r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <assert.h>
typedef uint8_t UCHAR,BOOLEAN; typedef uint16_t USHORT;
typedef uint32_t ULONG; typedef int32_t LONG,NTSTATUS;
typedef uint64_t ULONGLONG; typedef size_t SIZE_T; typedef void VOID;
typedef struct {ULONG LowPart;LONG HighPart;} LUID;
#define C_ASSERT(x) _Static_assert(x,#x)
#define FIELD_OFFSET(t,m) offsetof(t,m)
#define RtlCopyMemory memcpy
#define RtlZeroMemory(p,n) memset(p,0,n)
#define STATUS_SUCCESS 0
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xc0000001)
#define _IRQL_requires_(x)
#define _IRQL_requires_max_(x)
static void (*interrupt_writer)(volatile LONG *);
static unsigned atomic_reads;
static LONG InterlockedCompareExchange(volatile LONG *p,LONG desired,LONG compare){
 atomic_reads++;assert(atomic_reads<512);
 LONG old=__atomic_load_n(p,__ATOMIC_SEQ_CST);
 if(old==compare)__atomic_compare_exchange_n(p,&compare,desired,0,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST);
 if(interrupt_writer)interrupt_writer(p);
 return old;
}
static LONG InterlockedExchange(volatile LONG *p,LONG value){return __atomic_exchange_n(p,value,__ATOMIC_SEQ_CST);}
'''
test = r'''
#include <stdio.h>
#include "debug_report.h"
static TG_GPU_DEBUG_CACHE cache;
static TG_GPU_RECOVERY_EVENT next;
static void publish_during_read(volatile LONG *address){
 if(address==&cache.RecoveryWords[3]){
  interrupt_writer=NULL;
  TgGpuCacheRecovery(&cache,&next);
 }
}
static void reset_publish_during_read(volatile LONG *address){
 if(address==&cache.RecoveryWords[3]){
  interrupt_writer=NULL;
  TgGpuResetDebugCache(&cache);
  TgGpuCacheRecovery(&cache,&next);
 }
}
int main(int argc,char **argv){
 assert(argc==7);
 TG_GPU_DEBUG_REPORT out;
 UCHAR ext_buf[sizeof(TG_GPU_DEBUG_REPORT)+sizeof(TG_GPU_DIAG_BREADCRUMBS)];
 _Static_assert(sizeof(ext_buf)==344,"TGDB v4 is 344 bytes");
 TG_GPU_DIAG_BREADCRUMBS bc={.Version=4,.WorkerStage=12,.LastPagingKind=1,
  .FaultState=TgGpuBreadcrumbFaulted|(1u<<TgGpuBreadcrumbCommitStepShift)|TgGpuBreadcrumbMmioInFlight|
              TgGpuBreadcrumbPrivSysValid|TgGpuBreadcrumbPrivGpcValid,
  .Epoch=3,.ActiveEpoch=0,.FaultEpoch=3,.IsrProbeEnterCount=4,.IsrProbeDoneCount=4,
  .IsrEnterCount=1,.IsrMaskCount=1,.DpcCount=1,.CaptureCount=2,
  .CommitPermitCount=5,.LastMmioReg=0x57100cb8u,.MmioEnterCount=9,.MmioDoneCount=8,
  .RestartSite=6,.RestartStatus=0xc0000182,.RestartCleanup=0xc000009c,.RestartPmcIntr=0x40000000,
  .ResetSite=10,.ResetStatus=0x80000011};
 bc.FaultState|=TgGpuBreadcrumbRestartPmcSampled;
 TG_GPU_RECOVERY_EVENT first={.Version=1,.Source=5,.AdapterLuid={0x1234,2},
  .Status=(NTSTATUS)0xc00000b5,.SubmissionFence=77,.LastCompletedFence=76};
 TG_GPU_EXECUTION_EVENT execution={.Version=1,.Source=1,.Stage=7,.SubmissionFence=77,.Expected=8,.Observed=7};
 assert(TgGpuCopyDebugReport(&cache,76,0x141,&out,sizeof(out))==0&&!out.Flags);
 TgGpuCacheRecovery(&cache,&first);TgGpuCacheExecution(&cache,&execution);
 assert(TgGpuCopyDebugReport(&cache,76,0x141,&out,sizeof(out))==0&&out.Flags==3);
 assert(!memcmp(&out.Recovery,&first,sizeof(first))&&!memcmp(&out.Execution,&execution,sizeof(execution)));
 FILE *f=fopen(argv[1],"wb");assert(f&&fwrite(&out,1,sizeof(out),f)==sizeof(out));fclose(f);
 assert(TgGpuCopyDebugReportEx(&cache,76,0x141,&bc,ext_buf,sizeof(ext_buf))==0);
 f=fopen(argv[5],"wb");assert(f&&fwrite(ext_buf,1,sizeof(ext_buf),f)==sizeof(ext_buf));fclose(f);
 /* Produce fallback v3 and v2 from the same v4 producer, including intermediate capacities. */
 for(unsigned size=320;size<sizeof(ext_buf);size++){
  memset(ext_buf,0xa5,sizeof(ext_buf));atomic_reads=0;
  assert(TgGpuCopyDebugReportEx(&cache,76,0x141,&bc,ext_buf,size)==0);
  const unsigned end=size<336?320:336;USHORT version;ULONG state,bytes;
  memcpy(&version,ext_buf+256,sizeof(version));memcpy(&bytes,ext_buf+8,sizeof(bytes));
  memcpy(&state,ext_buf+256+FIELD_OFFSET(TG_GPU_DIAG_BREADCRUMBS,FaultState),sizeof(state));
  assert(version==(size<336?2:3)&&bytes==end);
  assert(!!(state&TgGpuBreadcrumbRestartPmcSampled)==(size>=336));
  for(unsigned i=end;i<sizeof(ext_buf);i++)assert(ext_buf[i]==0xa5);
 }
 atomic_reads=0;assert(TgGpuCopyDebugReportEx(&cache,76,0x141,&bc,ext_buf,336)==0);
 f=fopen(argv[3],"wb");assert(f&&fwrite(ext_buf,1,336,f)==336);fclose(f);
 atomic_reads=0;assert(TgGpuCopyDebugReportEx(&cache,76,0x141,&bc,ext_buf,320)==0);
 f=fopen(argv[4],"wb");assert(f&&fwrite(ext_buf,1,320,f)==320);fclose(f);atomic_reads=0;
 /* 256-byte capacity on TgGpuCopyDebugReportEx stays 100% compatible with 256-byte schema. */
 assert(TgGpuCopyDebugReportEx(&cache,76,0x141,&bc,&out,sizeof(out))==0&&out.ReportBytes==256&&out.WrittenBytes==256&&out.Flags==3);
 TG_GPU_TDR_EVENT contract={.Version=1,.Operation=TgGpuTdrQueryEngine,.Phase=1,
  .Flags=TgGpuTdrSubmittedValid|TgGpuTdrResultValid|TgGpuTdrEngineSnapshot|
         TgGpuTdrQuerySampleValid|TgGpuTdrHealthy|TgGpuTdrQueuePending|TgGpuTdrIdentityValid,
  .Engine=0x12345678,.AdapterLuid={0x1234,2},.LastSubmittedFence=79,
  .LastCompletedFence=78,.Result=1,.QuerySampleFence=77};
 f=fopen(argv[2],"wb");assert(f&&fwrite(&contract,1,sizeof(contract),f)==sizeof(contract));fclose(f);
 /* A failed ResetFromTimeout return names its step (10 = DispatchGate). */
 TG_GPU_TDR_EVENT reset_contract={.Version=1,.Operation=TgGpuTdrResetAdapter,.Phase=1,
  .Flags=TgGpuTdrSubmittedValid|TgGpuTdrEngineSnapshot|TgGpuTdrIdentityValid|
         TgGpuTdrResetting|TgGpuTdrResetSiteValid,
  .Engine=0x12345678,.AdapterLuid={0x1234,2},.Status=(NTSTATUS)0x80000011,
  .LastSubmittedFence=79,.LastCompletedFence=78,.Result=10};
 f=fopen(argv[6],"wb");assert(f&&fwrite(&reset_contract,1,sizeof(reset_contract),f)==sizeof(reset_contract));fclose(f);
 /* If the interrupted writer cannot finish, return immediately; no spin. */
 cache.RecoverySequence=3;atomic_reads=0;
 assert(TgGpuCopyDebugReport(&cache,76,0x141,&out,sizeof(out))==0);
 assert(out.Flags==(TgGpuDebugRecoveryBusy|TgGpuDebugExecutionValid)&&!out.Recovery.Version);
 assert(atomic_reads==41); /* one odd sequence + complete 38-word execution */
 cache.RecoverySequence=2;next=first;next.SubmissionFence=88;next.LastCompletedFence=87;
 interrupt_writer=publish_during_read;atomic_reads=0;
 assert(TgGpuCopyDebugReport(&cache,87,0x117,&out,sizeof(out))==0);
 assert(out.Flags==(TgGpuDebugRecoveryBusy|TgGpuDebugExecutionValid));
 const UCHAR *discarded=(const UCHAR *)&out.Recovery;
 for(unsigned i=0;i<sizeof(first);i++)assert(discarded[i]==0);
 atomic_reads=0;assert(TgGpuCopyDebugReport(&cache,87,0x117,&out,sizeof(out))==0);
 assert(out.Flags==3&&out.Recovery.SubmissionFence==88&&out.Reason==0x117);
 /* Reset and a fresh publication must not reuse a reader's old sequence. */
 cache.RecoverySequence=0;TgGpuCacheRecovery(&cache,&first);
 next=first;next.Source=2;next.AdapterLuid.LowPart=0x2222;next.SubmissionFence=88;
 interrupt_writer=reset_publish_during_read;atomic_reads=0;
 assert(TgGpuCopyDebugReport(&cache,87,0x117,&out,sizeof(out))==0);
 assert(out.Flags==(TgGpuDebugRecoveryBusy|TgGpuDebugExecutionBusy));
 for(unsigned i=0;i<sizeof(out.Recovery);i++)assert(!((UCHAR *)&out.Recovery)[i]);
 atomic_reads=0;assert(TgGpuCopyDebugReport(&cache,87,0x117,&out,sizeof(out))==0);
 assert(out.Flags==(TgGpuDebugRecoveryValid|TgGpuDebugExecutionBusy));
 assert(!memcmp(&out.Recovery,&next,sizeof(next)));
 TgGpuCacheExecution(&cache,&execution);
 cache.RecoverySequence=(LONG)0xfffffffeu;TgGpuCacheRecovery(&cache,&first);
 assert(cache.RecoverySequence==2);
 /* Initialization invalidates used records without restarting their sequence. */
 TgGpuResetDebugCache(&cache);atomic_reads=0;
 assert(TgGpuCopyDebugReport(&cache,76,0x117,&out,sizeof(out))==0&&
        out.Flags==(TgGpuDebugRecoveryBusy|TgGpuDebugExecutionBusy));
 assert(atomic_reads==2);
 TgGpuCacheRecovery(&cache,&first);TgGpuCacheExecution(&cache,&execution);
 cache.ExecutionSequence|=1;atomic_reads=0;
 assert(TgGpuCopyDebugReport(&cache,76,0x141,&out,sizeof(out))==0);
 assert(out.Flags==(TgGpuDebugRecoveryValid|TgGpuDebugExecutionBusy));
 const UCHAR *unavailable=(const UCHAR *)&out.Execution;
 for(unsigned i=0;i<sizeof(out.Execution);i++)assert(!unavailable[i]);
 cache.ExecutionSequence=2;
 for(unsigned n=0;n<=sizeof(out)+2;n++){
  UCHAR guarded[sizeof(out)+8];memset(guarded,0xa5,sizeof(guarded));atomic_reads=0;
  NTSTATUS status=TgGpuCopyDebugReport(&cache,76,0x116,guarded+3,n);
  unsigned bytes=n<32?0:n<sizeof(out)?n:sizeof(out);
  assert(status==(n<32?STATUS_UNSUCCESSFUL:0));
  for(unsigned i=0;i<3;i++)assert(guarded[i]==0xa5);
  for(unsigned i=3+bytes;i<sizeof(guarded);i++)assert(guarded[i]==0xa5);
  if(bytes){
   memset(&out,0,sizeof(out));memcpy(&out,guarded+3,bytes);
   assert(out.WrittenBytes==bytes&&out.ReportBytes==256);
   assert(!!(out.Flags&TgGpuDebugRecoveryValid)==(bytes>=104));
   assert(!!(out.Flags&TgGpuDebugExecutionValid)==(bytes==256));
  }
 }
 puts("PASS: actual dump-cache publication, interrupted/changed snapshots, wrap, truncation, unaligned output and bounded reads");
}
'''
with tempfile.TemporaryDirectory(prefix='tg-debug-report-') as directory:
    path = Path(directory)
    (path / 'ntddk.h').write_text(wdk)
    (path / 'test.c').write_text(test)
    subprocess.run(['clang', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-I' + str(path),
                    '-I' + str(root / 'windows'), str(path / 'test.c'),
                    '-o', str(path / 'test')], check=True)
    wire = path / 'report.bin'
    tdr_wire = path / 'tdr.bin'
    ext_wire = path / 'report320.bin'
    v3_wire = path / 'report336.bin'
    v4_wire = path / 'report344.bin'
    reset_tdr_wire = path / 'tdr-reset.bin'
    subprocess.run([str(path / 'test'), str(wire), str(tdr_wire), str(v3_wire), str(ext_wire),
                    str(v4_wire), str(reset_tdr_wire)], check=True)
    sys.path.insert(0, str(root / 'tools'))
    from decode_debug_report import decode, HEADER
    full = v4_wire.read_bytes()
    current = decode(full)
    reset = current['breadcrumbs']
    assert len(full)==344 and current['report_bytes']==current['written_bytes']==344
    assert reset['version']==4 and reset['restart_site_name']=='IoStatus'
    assert reset['restart_status']=='0xc0000182' and reset['restart_pmc_intr']=='0x40000000'
    assert reset['reset_site']==10 and reset['reset_site_name']=='DispatchGate'
    assert reset['reset_status']=='0x80000011' and reset['reset_deferred'] is False
    # A successful reset that left a return for restart keeps the same two
    # words: the deferred site and the error of that return, not the DDI status.
    for site, name in ((14, 'DeferredRail'), (15, 'DeferredClock')):
        deferred = bytearray(full)
        deferred[336:344] = struct.pack('<2I', site, 0xc000009c)
        deferred = decode(bytes(deferred))['breadcrumbs']
        assert deferred['reset_site_name']==name and deferred['reset_deferred'] is True
        assert deferred['reset_status']=='0xc000009c'
    extended = v3_wire.read_bytes()
    restart = decode(extended)['breadcrumbs']
    assert len(extended)==336 and restart['version']==3 and restart['restart_site_name']=='IoStatus'
    assert restart['restart_status']=='0xc0000182' and restart['restart_cleanup']=='0xc000009c'
    assert restart['restart_pmc_intr']=='0x40000000' and 'reset_site' not in restart
    # The v3 fallback is the v4 record's first 336 bytes except length and version.
    assert extended[:8]==full[:8] and extended[16:256]==full[16:256] and extended[258:]==full[258:336]
    data = wire.read_bytes()
    report = decode(data)
    assert report['reason'] == '0x00000141' and report['last_completed_fence'] == 76
    assert report['report_bytes'] == 256 and report['written_bytes'] == 256 and report['breadcrumbs'] is None
    assert report['recovery']['submission_fence'] == 77
    assert report['execution']['stage_name'] == 'gpu_fence'
    assert report['execution']['expected'] == 8 and report['execution']['observed'] == 7
    # N3 / T10: Decode real 320-byte report with 64-byte v2 breadcrumbs trailer!
    ext_data = ext_wire.read_bytes()
    assert len(ext_data) == 320
    ext_report = decode(ext_data)
    assert ext_report['report_bytes'] == 320 and ext_report['written_bytes'] == 320
    assert ext_report['breadcrumbs']['version'] == 2
    assert ext_report['breadcrumbs']['worker_stage'] == 12
    assert ext_report['breadcrumbs']['isr_probe_enter_count'] == 4
    assert ext_report['breadcrumbs']['capture_count'] == 2
    assert ext_report['breadcrumbs']['commit_permit_count'] == 5
    assert ext_report['breadcrumbs']['last_mmio_reg'] == '0x57100cb8'
    assert ext_report['breadcrumbs']['mmio_enter_count'] == 9
    assert ext_report['breadcrumbs']['mmio_done_count'] == 8
    assert ext_report['breadcrumbs']['mmio_in_flight'] is True
    assert ext_report['breadcrumbs']['commit_step_name'] == 'mmio_in_flight'
    assert ext_report['breadcrumbs']['faulted'] and ext_report['breadcrumbs']['priv_sys_valid']
    # Verify all 3 non-in-flight commit stages (pre-PDB, after-PDB, after-TRIGGER) distinguish cleanly.
    from decode_debug_report import BREADCRUMBS_V2
    for step_id, reg_val, enter_c, done_c, expected_name in (
        (1, 0, 8, 8, 'permitted_pre_mmio'),
        (2, 0x57100cb8, 9, 9, 'partial_after_reg0'),
        (3, 0x57100cbc, 10, 10, 'commit_done'),
    ):
        bc_tuple = list(BREADCRUMBS_V2.unpack_from(ext_data, 256))
        bc_tuple[3] = (bc_tuple[3] & ~0x70) | (step_id << 4)
        bc_tuple[15] = reg_val
        bc_tuple[16] = enter_c
        bc_tuple[17] = done_c
        step_rep = decode(ext_data[:256] + BREADCRUMBS_V2.pack(*bc_tuple))
        assert step_rep['breadcrumbs']['commit_step_name'] == expected_name
        assert step_rep['breadcrumbs']['mmio_in_flight'] is False
        assert step_rep['breadcrumbs']['commit_uncertain'] is False
    # N3 v6 counterexample: torn {enter=0, done=1} or explicit TgGpuBreadcrumbCommitUncertain (0x80)
    # MUST report commit_uncertain=True and mmio_in_flight=False (never false mmio_in_flight!).
    for f_bits, enter_c, done_c in (
        (0x010 | 0x080, 0, 1),
        (0x010 | 0x040, 0, 1),
        (0x020 | 0x080, 4, 4),
    ):
        bc_tuple = list(BREADCRUMBS_V2.unpack_from(ext_data, 256))
        bc_tuple[3] = (bc_tuple[3] & ~0xf0) | f_bits
        bc_tuple[16] = enter_c
        bc_tuple[17] = done_c
        torn_rep = decode(ext_data[:256] + BREADCRUMBS_V2.pack(*bc_tuple))
        assert torn_rep['breadcrumbs']['commit_uncertain'] is True
        assert torn_rep['breadcrumbs']['mmio_in_flight'] is False
        assert torn_rep['breadcrumbs']['commit_step_name'] == 'uncertain'
    # Reject mismatched 256/320 headers or bad breadcrumb version (0 or 3).
    bad320 = list(HEADER.unpack_from(ext_data)); bad320[2] = 256
    bad344 = list(HEADER.unpack_from(full)); bad344[2] = bad344[3] = 352
    for candidate in (full[:-1], full[:256]+b'\x03\x00'+full[258:], extended[:256]+b'\x04\x00'+extended[258:],
                      HEADER.pack(*bad344) + full[32:] + bytes(8),
                      extended[:-1], extended[:256]+b'\x02\x00'+extended[258:], HEADER.pack(*bad320) + ext_data[32:], ext_data[:319],
                      ext_data[:256] + b'\x00\x00' + ext_data[258:],
                      ext_data[:256] + b'\x03\x00' + ext_data[258:]):
        try:
            decode(candidate)
        except ValueError:
            pass
        else:
            raise AssertionError('accepted malformed breadcrumbs report')
    # Parse the actual C wire layout, then check incomplete/contradictory headers.
    for written, flags, accepted in ((32, 4, True), (104, 5, True), (256, 10, True),
                                    (32, 5, False), (104, 7, False), (256, 9, False),
                                    (256, 3, True)):
        header = list(HEADER.unpack_from(data));header[3] = written;header[5] = flags
        candidate = HEADER.pack(*header) + data[32:written]
        try:
            parsed = decode(candidate)
        except ValueError:
            assert not accepted
        else:
            assert accepted
    for candidate in (data[:31], data[:-1], b'BAD!' + data[4:]):
        try:
            decode(candidate)
        except ValueError:
            pass
        else:
            raise AssertionError('accepted a truncated/incompatible report')
    print('PASS: decoder accepts the actual C layout and rejects missing/conflicting records')
    from decode_recovery import TDR_PAYLOAD, _decode_event
    tdr_data = tdr_wire.read_bytes()
    observed = _decode_event(8, 1, tdr_data, {})
    assert TDR_PAYLOAD.size == len(tdr_data) == 64
    assert observed['operation'] == 'query_engine' and observed['result'] == 1
    assert observed['last_submitted_fence'] == 79 and observed['last_completed_fence'] == 78
    assert observed['previous_query_fence'] == 77 and observed['queue']['pending']
    assert observed['adapter_luid'] == '0000000200001234'
    original = list(TDR_PAYLOAD.unpack(tdr_data))
    for index, value in ((0, 2), (1, 6), (2, 0), (3, 4), (3, 8192), (3, 16384 | 1 | 2 | 4), (7, -1), (12, 2)):
        row = list(original); row[index] = value
        try:
            _decode_event(8, 1, TDR_PAYLOAD.pack(*row), {})
        except ValueError:
            pass
        else:
            raise AssertionError('accepted inconsistent TDR validity or output')
    row = list(original);row[1] = 1;row[2] = 0;row[3] = 1 | 4 | 4096;row[12] = row[13] = 0
    entry = _decode_event(8, 1, TDR_PAYLOAD.pack(*row), {})
    assert entry['status'] is None and entry['result'] is None and entry['queue'] is None
    row = list(original);row[1] = 5;row[3] = 2;row[5] = row[6] = row[10] = row[11] = row[13] = 0
    query = _decode_event(8, 1, TDR_PAYLOAD.pack(*row), {})
    assert query['result'] == 1 and query['last_submitted_fence'] is None
    assert query['last_completed_fence'] is None and query['adapter_luid'] is None
    row = list(original);row[1] = 4;row[3] = 1 | 4 | 32 | 512 | 4096
    row[7] = -1073741823;row[12] = row[13] = 0;row[14] = -1073741643
    failed = _decode_event(8, 1, TDR_PAYLOAD.pack(*row), {})
    assert failed['result'] is None and failed['status'] == '0xc0000001'
    assert failed['queue']['failure_status'] == '0xc00000b5'
    for row in (original,):
        assert _decode_event(8, 1, TDR_PAYLOAD.pack(*row), {})['reset_site'] is None
    reset_data = reset_tdr_wire.read_bytes()
    failed_reset = _decode_event(8, 1, reset_data, {})
    assert failed_reset['operation'] == 'reset_adapter' and failed_reset['phase'] == 'return'
    assert failed_reset['status'] == '0x80000011' and failed_reset['reset_site'] == 'DispatchGate'
    assert failed_reset['result'] is None and failed_reset['resetting'] is True
    assert failed_reset['last_submitted_fence'] == 79 and failed_reset['last_completed_fence'] == 78
    reset_row = list(TDR_PAYLOAD.unpack(reset_data))
    assert failed_reset['reset_deferred'] is False
    # The site is only a reset_adapter return field, with an in-range step. A
    # failing step needs a failed status; a Deferred site (14, 15) needs success.
    for index, value in ((1, 2), (1, 4), (2, 0), (7, 0), (12, 0), (12, 14), (12, 15), (12, 16),
                         (3, reset_row[3] | 2)):
        row = list(reset_row); row[index] = value
        try:
            _decode_event(8, 1, TDR_PAYLOAD.pack(*row), {})
        except ValueError:
            pass
        else:
            raise AssertionError('accepted an inconsistent reset site')
    for site, name in ((14, 'DeferredRail'), (15, 'DeferredClock')):
        row = list(reset_row); row[7] = 0; row[12] = site
        deferred = _decode_event(8, 1, TDR_PAYLOAD.pack(*row), {})
        assert deferred['status'] == '0x00000000' and deferred['reset_site'] == name
        assert deferred['reset_deferred'] is True and deferred['result'] is None
        # Not on entry, not on another operation, and never beside a result.
        for index, value in ((2, 0), (1, 2), (3, row[3] | 2)):
            bad = list(row); bad[index] = value
            try:
                _decode_event(8, 1, TDR_PAYLOAD.pack(*bad), {})
            except ValueError:
                pass
            else:
                raise AssertionError('accepted an inconsistent deferred reset site')
    print('PASS: TDR C wire layout, actual-output validity and unavailable-field decoding')
