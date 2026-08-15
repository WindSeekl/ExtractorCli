import argparse, io, json, math, struct, sys, time
from pathlib import Path
import numpy as np
from PIL import Image
ap=argparse.ArgumentParser(description='Rasterize parent.b3dm tiles into a city overview JPEG')
ap.add_argument('--root',type=Path,default=Path('/mnt/data/gisserver/tiles'))
ap.add_argument('--edge',type=int,default=2048)
args=ap.parse_args()
ROOT=args.root; EDGE=args.edge; OUT=ROOT/'overview-real-2048.jpg'
r=json.loads((ROOT/'tileset.json').read_text()); b=r['root']['boundingVolume']['box']
xmin,xmax=b[0]-abs(b[3]),b[0]+abs(b[3]); ymin,ymax=b[1]-abs(b[7]),b[1]+abs(b[7]); sx=(EDGE-1)/(xmax-xmin); sy=(EDGE-1)/(ymax-ymin)
C=np.zeros((EDGE,EDGE,3),np.uint8); D=np.full((EDGE,EDGE),-np.inf,np.float32)
def ac(g,B,i):
 a=g['accessors'][i];v=g['bufferViews'][a['bufferView']];t={5121:'u1',5123:'<u2',5125:'<u4',5126:'<f4'}[a['componentType']];n={'SCALAR':1,'VEC2':2,'VEC3':3}[a['type']];o=v.get('byteOffset',0)+a.get('byteOffset',0);return np.frombuffer(B,t,count=a['count']*n,offset=o).reshape(-1,n)
def rd(p):
 d=p.read_bytes();_,_,_,a,b,c,e=struct.unpack_from('<4sIIIIII',d);o=28+a+b+c+e;j,_=struct.unpack_from('<I4s',d,o+12);g=json.loads(d[o+20:o+20+j]);o+=20+j;n,_=struct.unpack_from('<I4s',d,o);return g,memoryview(d)[o+8:o+8+n]
def tx(g,B,m):
 q=g['materials'][m].get('pbrMetallicRoughness',{}).get('baseColorTexture')
 if not q:return None
 im=g['images'][g['textures'][q['index']]['source']];v=g['bufferViews'][im['bufferView']];o=v.get('byteOffset',0);return np.asarray(Image.open(io.BytesIO(B[o:o+v['byteLength']])).convert('RGBA'))
def draw(p,u,I,T):
 X=(p[:,0]-xmin)*sx;Y=(ymax-p[:,1])*sy;h,w=T.shape[:2]
 for q in I.reshape(-1,3):
  a,b,c=map(int,q);x0,x1,x2=X[[a,b,c]];y0,y1,y2=Y[[a,b,c]];A=(x1-x0)*(y2-y0)-(y1-y0)*(x2-x0)
  if abs(A)<1e-7:continue
  xa,xb=max(0,int(math.floor(min(x0,x1,x2)))),min(EDGE-1,int(math.ceil(max(x0,x1,x2))));ya,yb=max(0,int(math.floor(min(y0,y1,y2)))),min(EDGE-1,int(math.ceil(max(y0,y1,y2))))
  if xa>xb or ya>yb:continue
  xx,yy=np.meshgrid(np.arange(xa,xb+1,dtype=np.float32),np.arange(ya,yb+1,dtype=np.float32));wa=((x1-xx)*(y2-yy)-(y1-yy)*(x2-xx))/A;wb=((x2-xx)*(y0-yy)-(y2-yy)*(x0-xx))/A;wc=1-wa-wb;m=(wa>=-1e-4)&(wb>=-1e-4)&(wc>=-1e-4)
  z=wa*p[a,2]+wb*p[b,2]+wc*p[c,2];d=D[ya:yb+1,xa:xb+1];m&=z>d
  if not m.any():continue
  U=wa*u[a,0]+wb*u[b,0]+wc*u[c,0];V=wa*u[a,1]+wb*u[b,1]+wc*u[c,1];rgba=T[np.clip((V*(h-1)).astype(int),0,h-1),np.clip((U*(w-1)).astype(int),0,w-1)];m&=rgba[:,:,3]>0
  if m.any():C[ya:yb+1,xa:xb+1][m]=rgba[m,:3];d[m]=z[m]
start=time.time();ok=bad=0;F=list(ROOT.glob('Tiles/*/parent.b3dm'))
for i,f in enumerate(F,1):
 try:
  g,B=rd(f)
  for M in g.get('meshes',[]):
   for q in M.get('primitives',[]):
    at=q.get('attributes',{});T=tx(g,B,q['material']) if 'material'in q else None
    if T is not None and 'POSITION'in at and 'TEXCOORD_0'in at and 'indices'in q:draw(ac(g,B,at['POSITION']).astype('f4'),ac(g,B,at['TEXCOORD_0']).astype('f4'),ac(g,B,q['indices']).ravel(),T)
  ok+=1
 except Exception as e:
  bad+=1
  if bad<10:print('error',f.name,repr(e),flush=True)
 if i%50==0:print(f'progress {i}/{len(F)} ok={ok} bad={bad} elapsed={time.time()-start:.0f}s',flush=True)
coverage=float(np.isfinite(D).mean());Image.fromarray(C).save(OUT,'JPEG',quality=90,optimize=True,progressive=True);print(f'complete coverage={coverage:.2%} bytes={OUT.stat().st_size} elapsed={time.time()-start:.1f}s',flush=True)
if coverage<.01:sys.exit(2)

