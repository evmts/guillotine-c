import glob, json, subprocess, sys, statistics
files = [f for f in sorted(glob.glob('/tmp/workloads/*.json')) if 'tx' in json.load(open(f))]
assert len(files)==45, len(files)
failed = 0
for mode in sys.argv[1:] or ['warm','cold']:
 ratios=[]
 for path in files:
  def run(binary,engine):
   return json.loads(subprocess.check_output([binary,'--workload',path,'--engine',engine,'--mode',mode,'--warmup','1','--min-samples','3','--max-samples','3','--target-ms','0']))
  a=run('/tmp/bins/guillotine-compare','guillotine')
  b=run('./build/guillotine-c-bench','guillotine-c')
  diff=[k for k in ('status','workload','mode','success','gas_used','output_hex') if a[k]!=b[k]]
  failed+=bool(diff)
  ratios.append(a['median_ns']/b['median_ns'])
  print(mode,b['workload'],a['gas_used'],b['gas_used'],int(a['median_ns']),int(b['median_ns']),','.join(diff) or 'PASS',flush=True)
 print(mode,'median speed ratio',statistics.median(ratios))
print('mismatches',failed)
sys.exit(bool(failed))
