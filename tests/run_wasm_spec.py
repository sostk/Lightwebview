#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Runs the official WebAssembly core tests through a page's WebAssembly object.

wabt's wast2json makes the input, from the specification at tag wg-2.0.draft1 (wasm 2.0; no vectors):
  for f in spec/test/core/*.wast; do wast2json $f -o json/$(basename $f .wast).json; done
Expected: all pass but two lines of conversions.wast, whose signalling NaN loses its bits in a script number.

usage: run_wasm_spec.py <lwv> <json dir> [name ...]
"""
import sys,os,json,base64,subprocess,http.server,threading,functools
lwv,d=sys.argv[1:3]; names=sys.argv[3:] or sorted(f[:-5] for f in os.listdir(d) if f.endswith('.json'))
JS=r'''
const b64=s=>Uint8Array.from(atob(s),c=>c.charCodeAt(0));
const dv=new DataView(new ArrayBuffer(8));
const print={print(){},print_i32(){},print_i64(){},print_f32(){},print_f64(){},print_i32_f32(){},print_f64_f64(){}};
const spectest={...print,global_i32:666,global_i64:666n,global_f32:666.6,global_f64:666.6,table:new WebAssembly.Table({initial:10,maximum:20,element:'anyfunc'}),memory:new WebAssembly.Memory({initial:1,maximum:2})};
const reg={spectest}; let cur=null; const named={}; const ext=[]; const E=i=>ext[i]??={ext:i};
const arg=v=>{const s=v.value;switch(v.type){case'i32':return Number(BigInt(s))|0;case'i64':return BigInt.asIntN(64,BigInt(s));
 case'f32':if(String(s).startsWith('nan'))return NaN;dv.setUint32(0,Number(s));return dv.getFloat32(0);case'f64':if(String(s).startsWith('nan'))return NaN;dv.setBigUint64(0,BigInt(s));return dv.getFloat64(0);
 case'externref':return s==='null'?null:E(Number(s));case'funcref':return null;}throw Error('type '+v.type)};
const same=(g,v)=>{if(v.type==='funcref')return v.value==='null'?g===null:typeof g==='function'||v.value===undefined;if(v.type==='externref'&&v.value===undefined)return g!==null;const w=arg(v);if(typeof w==='number'&&w!==w)return g!==g;if(typeof w==='number'&&g!==g)return false;return Object.is(g,w)};
const act=a=>{const i=a.module?named[a.module]:cur;const f=i.exports[a.field];if(a.type==='get')return f.value;return f(...a.args.map(arg))};
const inst=(f)=>new WebAssembly.Instance(new WebAssembly.Module(b64(F[f])),reg);
let ok=0,bad=[];const fail=(c,m)=>bad.push(c.line+' '+c.type+': '+m);
const MSG=[[/out of bounds memory/,/out of bounds/],[/indirect call/,/indirect/],[/exhausted/,/stack/]];
for(const c of T.commands){try{switch(c.type){
 case'module':cur=null;cur=inst(c.filename);if(c.name)named[c.name]=cur;ok++;break;
 case'register':reg[c.as]=(c.name?named[c.name]:cur).exports;break;
 case'action':act(c.action);ok++;break;
 case'assert_return':{let r=act(c.action);const e=c.expected;r=e.length>1?r:e.length?[r]:[];if(e.length!==r.length||!e.every((v,i)=>same(r[i],v)))fail(c,JSON.stringify(c.action.field)+' got '+r.map(String)+' want '+JSON.stringify(e));else ok++;break}
 case'assert_trap':case'assert_exhaustion':try{act(c.action);fail(c,'no trap: '+c.text)}catch(e){if(e instanceof WebAssembly.RuntimeError||c.type==='assert_exhaustion')e.message.includes(c.text)||c.type==='assert_exhaustion'||/uninitialized|undefined/.test(c.text)&&/uninitialized|undefined/.test(e.message)?ok++:fail(c,e.message+' want '+c.text);else fail(c,String(e))}break;
 case'assert_uninstantiable':try{inst(c.filename);fail(c,'instantiated')}catch(e){e instanceof WebAssembly.RuntimeError?ok++:fail(c,String(e))}break;
 case'assert_unlinkable':try{inst(c.filename);fail(c,'linked: '+c.text)}catch(e){e instanceof WebAssembly.LinkError||e instanceof TypeError?ok++:fail(c,String(e))}break;
 case'assert_invalid':case'assert_malformed':if(c.module_type==='text')break;if(WebAssembly.validate(b64(F[c.filename])))fail(c,'valid: '+c.text);else ok++;break;
 default:fail(c,'unknown command')}}catch(e){fail(c,String(e)+(e.stack||'').slice(0,200))}}
console.log('RESULT '+JSON.stringify({ok,bad:bad.length,first:bad.slice(0,6)}));
'''
pages={}
class H(http.server.BaseHTTPRequestHandler):
    def do_GET(s):
        b=pages.get(s.path[1:],b''); s.send_response(200); s.send_header('content-type','text/html'); s.end_headers(); s.wfile.write(b)
    def log_message(s,*a): pass
sv=http.server.ThreadingHTTPServer(('127.0.0.1',0),H); threading.Thread(target=sv.serve_forever,daemon=True).start()
tot=[0,0,0]
for n in names:
    t=json.load(open(f'{d}/{n}.json')); F={}
    for c in t['commands']:
        fn=c.get('filename')
        if fn and fn.endswith('.wasm'): F[fn]=base64.b64encode(open(f'{d}/{fn}','rb').read()).decode()
    pages[n]=('<script>const T='+json.dumps(t).replace('</','<\\/')+';const F='+json.dumps(F)+';\n'+JS+'</script>').encode()
    try: r=subprocess.run([lwv,f'http://127.0.0.1:{sv.server_port}/{n}','--console','--errors','--timeout','60000'],capture_output=True,text=True,timeout=90); o=r.stdout+r.stderr; rc=r.returncode
    except subprocess.TimeoutExpired: o='';rc='timeout'
    l=[x for x in o.splitlines() if 'RESULT ' in x]
    if not l: print(n,'NO RESULT',rc,o[-300:]); tot[2]+=1; continue
    x=json.loads(l[0].split('RESULT ',1)[1]); tot[0]+=x['ok']; tot[1]+=x['bad']
    if x['bad']: print(n,x['ok'],'ok',x['bad'],'bad',*x['first'],sep='\n   ')
print('TOTAL ok',tot[0],'bad',tot[1],'no result',tot[2],'files',len(names))
