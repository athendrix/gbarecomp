// Runs subset.c's gbacc output in node and prints the same lines native_main.c prints.
import fs from 'fs';
import {execFileSync} from 'child_process';
const [wasmFile, symFile, hookWasm] = process.argv.slice(2);
const mem = new WebAssembly.Memory({initial: 2});
const table = new WebAssembly.Table({initial: 4, element: 'anyfunc'});
const u32 = new Uint32Array(mem.buffer);
const syms = Object.fromEntries(fs.readFileSync(symFile,'utf8').trim().split('\n').map(l=>l.split(' ')));
const A = n => Number(syms[n]);
const hk = (x) => { const i = A('counter')>>2; u32[i] = (u32[i] + Math.imul(x,2))>>>0; };
const hookInst = new WebAssembly.Instance(new WebAssembly.Module(fs.readFileSync(hookWasm)), {e:{hk}});
table.set(1, hookInst.exports.f); u32[A('hook')>>2] = 1;
const inst = new WebAssembly.Instance(new WebAssembly.Module(fs.readFileSync(wasmFile)),
  { env: { memory: mem, table, jit_helper: x => (Math.imul(x,3)+1)>>>0 } });
const e = inst.exports;
const seeds=[0,1,2,3,5,7,0x80,0x81,0x85,0xffffffff,0x80000000,12345,99999,0x7fffffff];
const h = x => (x>>>0).toString(16).padStart(8,'0');
let out = '';
for (const a of seeds) { for (let jj=0; jj<seeds.length; jj++) { const b = seeds[jj];
  out += h(e.t_arith(a,b))+' '+h(e.t_mem(a,b))+' ';
  if (jj < 8) out += h(e.t_flow((a+jj)>>>0))+' '+h(e.t_dense((a%20+jj)>>>0))+' '+h(e.t_call((a+jj)>>>0))+' ';
  out += '\n'; } }
out += h(e.t_tail_run(1000)) + '\n';
const R = A('st')>>2; for (let i=0;i<16;i++) out += u32[R+i].toString(16)+' '; out += u32[R+16].toString(16)+'\n';
process.stdout.write(out);
