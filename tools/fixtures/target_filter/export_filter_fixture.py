"""Export replay fixtures for tools/target_filter_tests.cpp (Orange target filter v1, 2026-12-01).
For a few session-cameras: the in-dish detections (outside spots removed, as the rim gate does) in a window of
N rows starting at the window with the most relocations, with sim decisions at the v1 defaults
(gate 3 mm, 300 mm/s, relocate 500 ms, cluster 2 mm, gap 100 ms, acquire 100 ms; lock never dropped).
Times in the reference run are exact (window-relative int ns -> ms), unlike sim.py, whose absolute ms doubles
round to ~244 ns.
Columns: t_ns, cx_px, cy_px, expected (0 rejected, 1 accepted, 2 relocated or acquired). Header: ppmm."""
import numpy as np, sys, os
from sim_relock import simulate_relock, DATA, G
OUT=sys.argv[1]; N=int(sys.argv[2]) if len(sys.argv)>2 else 12000
P=dict(gmin=3.0,vmax=300.0,cap=None,persist=500.0,clus=2.0,hold=1000.0,pregate=True,relock_ms=1e18,acq=100.0)
for k in sys.argv[3:]:
    D=DATA[k]; out=np.asarray(D['out']); keep=np.flatnonzero(~out)
    z=np.load(f'npz/{k}.npz'); det=np.flatnonzero(z['nd']>0); ts=z['ts'][det][keep]; x=z['x'][det][keep]; y=z['y'][det][keep]
    # window: most relocations / rejections in N rows, starting from a fresh filter (simulate on the window itself)
    acc_full=simulate_relock(D,**P)[keep]; bad=(acc_full!=1).astype(int); c=np.convolve(bad,np.ones(N,int),'valid')
    s=int(np.argmax(c)) if len(c) else 0; e=min(s+N,len(keep))
    sub=dict(t=list((ts[s:e]-ts[s]).astype(np.float64)/1e6),x=list(np.asarray(D['x'])[keep][s:e]),y=list(np.asarray(D['y'])[keep][s:e]),out=[False]*(e-s))
    acc=simulate_relock(sub,**P)
    ppmm=G[k]['ppmm']; path=os.path.join(OUT,f'{k}.csv')
    with open(path,'w') as f:
        f.write(f'# key={k} ppmm={ppmm!r} rows={e-s} start_row={s}\n')
        for i in range(e-s): f.write(f'{int(ts[s+i])},{float(x[s+i])!r},{float(y[s+i])!r},{int(acc[i]) if acc[i] in (0,1,2) else 0}\n')
    print(k,e-s,'accepted',int((acc==1).sum()),'rejected',int((acc==0).sum()),'reloc',int((acc==2).sum()),os.path.getsize(path))
