const $ = (id) => document.getElementById(id);
let state = {snapshot:{},reports:[],history:[],simulations:[]};
let activeSimulation = null;
let simulationData = null;
let playTimer = null;
let selectedModule = null;
let graphNodes = [];
let graphHit = [];

async function api(path, options={}) {
  const response = await fetch(path, {headers:{'Content-Type':'application/json'}, ...options});
  const data = await response.json();
  if (!response.ok) throw new Error(data.error || `Request failed (${response.status})`);
  return data;
}
function esc(value){return String(value??'').replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));}
function statusClass(value){return `status-${String(value||'UNKNOWN').replace(/[^A-Za-z0-9_-]/g,'_')}`;}
function reportStatus(report){return report?.run_status || report?.comparator_status || report?.status || 'NOT_RUN';}

async function refresh(){
  state=await api('/api/overview');
  const s=state.snapshot||{},repo=s.repository||{},formal=s.formalization||{},stats=s.statistics||{};
  $('connection').textContent='Connected to local artifact';
  $('project-name').textContent=formal.project||repo.root||'Lean artifact';
  $('project-scope').textContent=formal.scope||'Artifact source and recorded verification evidence';
  $('commit').textContent=repo.git_commit||'unavailable';
  $('clean-badge').textContent=repo.git_clean===true?'CLEAN':repo.git_clean===false?'DIRTY':'UNKNOWN';
  $('clean-badge').className='badge '+(repo.git_clean===true?'status-PASS':'');
  const metricData=[['Lean files',stats.lean_files],['Declarations',stats.declarations],['Dependency candidates',stats.dependency_edges],['Claims',Array.isArray(s.claims)?s.claims.length:formal.main_results]];
  $('metrics').innerHTML=metricData.map(([n,v])=>`<div class="metric"><strong>${Number(v||0).toLocaleString()}</strong><span>${esc(n)}</span></div>`).join('');
  const latest=[...state.reports].reverse().slice(0,8);
  $('status-cards').innerHTML=(latest.length?latest:[{mode:'Structural index',status:'NOT_RUN'},{mode:'Lean',status:'NOT_RUN'},{mode:'Comparator',status:'NOT_RUN'},{mode:'Numerical',status:'NOT_RUN'}]).map(x=>`<div class="status-tile"><span>${esc(x.mode)}</span><strong class="${statusClass(x.status)}">${esc(x.status)}</strong></div>`).join('');
  fillModules(); fillClaims(); fillEvidence(); fillReports(); fillHistory(); fillSimulations();
  drawDependencyGraph(); drawReportComparisonOptions();
  await pollJobs();
}

function fillModules(){
  const files=state.snapshot.files||[];
  const modules=[...new Set(files.map(x=>x.path))].sort();
  const select=$('module-select');
  select.innerHTML=modules.map(x=>`<option value="${esc(x)}">${esc(x)}</option>`).join('');
  if(selectedModule&&!modules.includes(selectedModule)) selectedModule=null;
  if(!selectedModule) selectedModule=modules[0]||null;
  if(selectedModule) select.value=selectedModule;
  $('decl-search').dispatchEvent(new Event('input'));
}
function fillClaims(){
  const claims=state.snapshot.claims||[];
  $('claim-list').innerHTML=claims.length?claims.map(c=>{const d=(state.snapshot.declarations||[]).find(x=>x.name===c.declaration);return `<div class="claim" data-decl="${esc(c.declaration)}" data-file="${esc(d?.file||c.file)}" data-line="${Number(d?.line||1)}"><strong>${esc(c.description)}</strong><small>${esc(c.declaration)} · metadata claim; proof status is recorded separately</small></div>`;}).join(''):'<div class="evidence-node"><strong>No formalization claims were found.</strong></div>';
  document.querySelectorAll('.claim[data-file]').forEach(el=>el.addEventListener('click',()=>loadSource(el.dataset.file,Number(el.dataset.line),el.dataset.decl)));
}
function fillEvidence(){
  const graph=state.snapshot.evidence_graph||{};
  $('graph-status').textContent=graph.status||'NOT_PROVIDED';
  $('graph-status').className='badge '+(graph.status==='loaded'?'status-PASS':'status-UNAVAILABLE');
  if(!graph.nodes?.length){$('evidence-graph').innerHTML='<div class="evidence-node"><strong>Artifact evidence manifest not provided</strong><small>Criticisms, sources, and resolution links are shown only when the artifact supplies observatory-evidence.yaml. No graph edges are inferred as proof.</small></div>';return;}
  const nodes=new Map(graph.nodes.map(n=>[n.id,n]));
  $('evidence-graph').innerHTML=graph.edges.map(e=>{
    const a=nodes.get(e.from),b=nodes.get(e.to);
    return `<div class="evidence-node" data-decl="${esc(a?.declaration||b?.declaration||'')}"><strong>${esc(a?.title||e.from)} <span class="edge">— ${esc(e.relation)} →</span> ${esc(b?.title||e.to)}</strong><small>${esc(a?.kind||'node')} → ${esc(b?.kind||'node')} · ${esc(a?.status||b?.status||'status not stated')}</small></div>`;
  }).join('')+graph.nodes.filter(n=>!graph.edges.some(e=>e.from===n.id||e.to===n.id)).map(n=>`<div class="evidence-node"><strong>${esc(n.title||n.id)}</strong><small>${esc(n.kind)} · ${esc(n.status||'status not stated')}</small></div>`).join('');
  document.querySelectorAll('#evidence-graph [data-decl]').forEach(el=>el.addEventListener('click',()=>{const name=el.dataset.decl;if(name){const d=(state.snapshot.declarations||[]).find(x=>x.name===name);if(d)loadSource(d.file,d.line,name);}}));
}
function fillReports(){
  const select=$('report-select');
  select.innerHTML=state.reports.map((r,i)=>`<option value="${i}">${esc(r.mode)} · ${esc(r.status)} · ${esc(r.started_at_utc||r.path)}</option>`).join('');
  select.onchange=()=>showReport(Number(select.value));
  if(state.reports.length) showReport(0); else $('report-view').textContent='No report supplied. Run metadata or structural verification to create a local record.';
}
function showReport(index){
  const item=state.reports[index]; $('report-view').textContent=item?JSON.stringify(item.report,null,2):'No report loaded.';
}
function fillHistory(){
  const items=[...state.history].reverse();
  $('history-table').innerHTML=items.length?`<div class="history-row"><b>Time</b><b>Kind</b><b>Evidence location</b><b>Status</b></div>`+items.map(x=>`<div class="history-row"><span>${esc(x.finished_at_utc||x.started_at_utc||'')}</span><span>${esc(x.kind||'run')}</span><span title="${esc(x.report||x.log||'')}">${esc(x.report||x.log||x.id)}</span><span class="status ${statusClass(x.status)}">${esc(x.status)}</span></div>`).join(''):'<div class="hint">No new runs recorded in this workbench yet.</div>';
}
function drawReportComparisonOptions(){
  const options=state.reports.map((x,i)=>`<option value="${i}">${esc(x.mode)} · ${esc(x.status)} · ${esc(x.started_at_utc||'')}</option>`).join('');
  $('history-a').innerHTML=options;$('history-b').innerHTML=options;
  if(state.reports.length>1)$('history-b').selectedIndex=state.reports.length-1;
}
function fillSimulations(){
  const options=state.simulations.map(x=>`<option value="${esc(x.id)}">${esc(x.label)} · step ${esc(x.run.completed_step)}</option>`).join('');
  $('sim-select').innerHTML=options||'<option value="">No experiment available</option>';
  for(const id of ['compare-a','compare-b'])$(id).innerHTML=options||'<option value="">No experiment available</option>';
  if(state.simulations.length){
    if(!activeSimulation||!state.simulations.some(x=>x.id===activeSimulation))activeSimulation=state.simulations[state.simulations.length-1].id;
    $('sim-select').value=activeSimulation;loadSimulation(activeSimulation);
  }else{activeSimulation=null;$('frame-empty').style.display='block';$('vorticity-frame').style.display='none';}
}

function searchDeclarations(){
  const q=$('decl-search').value.toLowerCase().trim();
  const declarations=state.snapshot.declarations||[];
  const results=declarations.filter(d=>!q||d.name.toLowerCase().includes(q)||d.file.toLowerCase().includes(q)).slice(0,150);
  $('decl-results').innerHTML=results.map(d=>`<div class="result-item" data-id="${d.id}"><b>${esc(d.kind)} ${esc(d.name)}</b><small>${esc(d.file)}:${d.line}</small></div>`).join('')||'<div class="hint" style="padding:10px">No declarations match.</div>';
  document.querySelectorAll('.result-item').forEach(el=>el.addEventListener('click',()=>{const d=declarations.find(x=>x.id===Number(el.dataset.id));if(d){selectedModule=d.file;$('module-select').value=d.file;drawDependencyGraph();loadSource(d.file,d.line,d.name);}}));
}
async function loadSource(path,line=1,label=''){
  $('source-title').textContent=`${path}${line?`:${line}`:''}${label?` · ${label}`:''}`;
  $('source-code').textContent='Loading Lean source…';
  try{const data=await api('/api/source?path='+encodeURIComponent(path));const lines=data.text.split(/\r?\n/);const start=Math.max(0,line-25);const end=Math.min(lines.length,line+100);$('source-code').textContent=lines.slice(start,end).map((x,i)=>`${String(start+i+1).padStart(5,' ')}  ${x}`).join('\n');}
  catch(e){$('source-code').textContent=e.message;}
}
function drawDependencyGraph(){
  const canvas=$('module-graph'),ctx=canvas.getContext('2d'),r=canvas.getBoundingClientRect(),dpr=window.devicePixelRatio||1;
  canvas.width=Math.max(1,r.width*dpr);canvas.height=Math.max(1,r.height*dpr);ctx.scale(dpr,dpr);
  const w=r.width,h=r.height;ctx.fillStyle='#0b141d';ctx.fillRect(0,0,w,h);
  const files=state.snapshot.files||[];const byPath=new Map(files.map(f=>[f.path,f]));
  const current=byPath.get(selectedModule)||files[0];if(!current){$('graph-caption').textContent='No indexed modules.';return;}
  const imports=(current.imports||[]).map(x=>x.module.replaceAll('.','/')+'.lean');
  const reverse=files.filter(f=>(f.imports||[]).some(i=>i.module.replaceAll('.','/')+'.lean'===current.path)).map(f=>f.path);
  const related=[...new Set([...imports.filter(p=>byPath.has(p)),...reverse])].slice(0,26);
  graphNodes=[current.path,...related];graphHit=[];
  const cx=w/2,cy=h/2,rad=Math.min(w,h)*.34;
  graphNodes.forEach((name,i)=>{const angle=graphNodes.length===1?0:(i-1)*2*Math.PI/Math.max(1,graphNodes.length-1);const x=i===0?cx:cx+Math.cos(angle)*rad,y=i===0?cy:cy+Math.sin(angle)*rad;graphHit.push({name,x,y});});
  for(const n of graphHit.slice(1)){ctx.beginPath();ctx.moveTo(cx,cy);ctx.lineTo(n.x,n.y);ctx.strokeStyle='#3b5669';ctx.stroke();}
  graphHit.forEach((n,i)=>{ctx.beginPath();ctx.arc(n.x,n.y,i===0?7:5,0,Math.PI*2);ctx.fillStyle=i===0?'#54d4c3':'#7daeff';ctx.fill();ctx.fillStyle='#dce7ec';ctx.font='9px system-ui';const label=n.name.split('/').pop().replace('.lean','');ctx.fillText(label.slice(0,20),n.x+7,n.y+3);});
  $('graph-caption').textContent=`${current.path} · ${imports.length} imported modules, ${reverse.length} dependents (lexical import structure)`;
}
function canvasGraphClick(ev){
  const rect=ev.currentTarget.getBoundingClientRect(),x=ev.clientX-rect.left,y=ev.clientY-rect.top;
  const hit=graphHit.slice(1).find(n=>Math.hypot(n.x-x,n.y-y)<14);if(hit){selectedModule=hit.name;$('module-select').value=hit.name;drawDependencyGraph();loadSource(hit.name,1);}
}

async function pollJobs(){
  try{
    const jobs=await api('/api/jobs');
    $('job-list').innerHTML=jobs.slice(-10).reverse().map(j=>`<div class="job"><div><b class="${statusClass(j.status)}">${esc(j.status)}</b> · ${esc(j.kind||'job')} <code>${esc(j.id)}</code><div class="hint">${esc(j.log||'')}</div></div>${j.status==='RUNNING'||j.status==='QUEUED'?`<button class="button cancel" data-id="${esc(j.id)}">Cancel</button>`:`<span>exit ${esc(j.exit_code)}</span>`}</div>`).join('');
    document.querySelectorAll('.cancel').forEach(b=>b.onclick=async()=>{await api('/api/cancel/'+encodeURIComponent(b.dataset.id),{method:'POST',body:'{}'});});
    if(jobs.some(j=>['RUNNING','QUEUED'].includes(j.status))){setTimeout(pollJobs,1000);}else if(jobs.length){const old=JSON.stringify(state.history);state.history=await api('/api/history');if(JSON.stringify(state.history)!==old){state=await api('/api/overview');fillHistory();fillReports();fillSimulations();}}
  }catch(e){$('job-list').textContent=e.message;}
}
async function runVerification(){
  try{const job=await api('/api/verification',{method:'POST',body:JSON.stringify({mode:$('verify-mode').value,target:$('verify-target').value})});$('job-list').innerHTML=`<div class="job"><b class="status-RUNNING">QUEUED</b><code>${esc(job.id)}</code></div>`;pollJobs();}
  catch(e){$('job-list').textContent=e.message;}
}

function parseCsv(text){const lines=text.trim().split(/\r?\n/);if(lines.length<2)return[];const keys=lines[0].split(',');return lines.slice(1).filter(Boolean).map(line=>{const v=line.split(',');return Object.fromEntries(keys.map((k,i)=>[k,Number(v[i])]));});}
async function loadSimulation(id){
  if(!id)return;activeSimulation=id;
  try{simulationData=await api('/api/simulation?id='+encodeURIComponent(id));const frames=simulationData.frames||[];$('frame-slider').min=0;$('frame-slider').max=Math.max(0,frames.length-1);$('frame-slider').value=0;$('frame-empty').style.display=frames.length?'none':'block';$('vorticity-frame').style.display=frames.length?'block':'none';drawFrame();drawDiagnostics();showDiagnosticSummary();}
  catch(e){$('diagnostic-summary').textContent=e.message;}
}
function drawFrame(){
  if(!simulationData?.frames?.length)return;const frames=simulationData.frames;const i=Math.min(Number($('frame-slider').value),frames.length-1);const step=frames[i];const img=$('vorticity-frame');img.src='/api/frame?id='+encodeURIComponent(activeSimulation)+'&name='+encodeURIComponent(`vorticity_${step}.svg`);const zoom=Number($('zoom-slider').value);img.style.width=`${Math.max(140,Number(simulationData.run.config.nx)*zoom)}px`;img.style.height=`${Math.max(140,Number(simulationData.run.config.ny)*zoom)}px`;img.alt=`Vorticity at simulation step ${step}`;}
function drawDiagnostics(){
  const canvas=$('diagnostic-plot'),ctx=canvas.getContext('2d'),r=canvas.getBoundingClientRect(),dpr=window.devicePixelRatio||1;canvas.width=Math.max(1,r.width*dpr);canvas.height=Math.max(1,r.height*dpr);ctx.scale(dpr,dpr);const w=r.width,h=r.height;ctx.fillStyle='#0a131c';ctx.fillRect(0,0,w,h);
  const rows=parseCsv(simulationData?.diagnostics_csv||''),key=$('metric-select').value; if(rows.length<2)return;
  const values=rows.map(x=>x[key]).filter(Number.isFinite);let lo=Math.min(...values),hi=Math.max(...values);if(lo===hi){lo-=1;hi+=1;}const zoom=Number($('plot-zoom').value);const margin=30;
  ctx.strokeStyle='#2c4353';ctx.lineWidth=1;for(let i=0;i<5;i++){const y=margin+(h-2*margin)*i/4;ctx.beginPath();ctx.moveTo(margin,y);ctx.lineTo(w-10,y);ctx.stroke();}
  ctx.strokeStyle='#54d4c3';ctx.lineWidth=2;ctx.beginPath();rows.forEach((row,i)=>{const x=margin+(w-margin-12)*(i/(rows.length-1));const raw=(row[key]-lo)/(hi-lo);const y=h-margin-(h-2*margin)*Math.min(1,Math.max(0.5+(raw-.5)*zoom,0));if(i===0)ctx.moveTo(x,y);else ctx.lineTo(x,y);});ctx.stroke();
  ctx.fillStyle='#96a9b5';ctx.font='10px system-ui';ctx.fillText(`${key}  min ${lo.toExponential(3)}  max ${hi.toExponential(3)}`,margin,15);ctx.fillText(`step ${rows[0].step}`,margin,h-7);ctx.fillText(`step ${rows.at(-1).step}`,w-80,h-7);
}
function showDiagnosticSummary(){
  const run=simulationData?.run||{},d=run.diagnostics||{};const fields=['completed_step','max_abs_vorticity','kinetic_energy','enstrophy','divergence_rms','poisson_residual','within_diffusion_limit'];
  $('diagnostic-summary').innerHTML=fields.map(k=>`<span class="diagnostic"><b>${esc(k)}</b> ${esc(k==='completed_step'?run[k]:d[k])}</span>`).join('')+`<span class="diagnostic">resumed ${esc(run.resumed?'yes':'no')} · from ${esc(run.resumed_from_step||0)}</span>`;
}
function togglePlayback(){if(playTimer){clearInterval(playTimer);playTimer=null;$('play-frame').textContent='▶ Play';return;}if(!simulationData?.frames?.length)return;$('play-frame').textContent='Ⅱ Pause';playTimer=setInterval(()=>{const max=Number($('frame-slider').max);$('frame-slider').value=Number($('frame-slider').value)>=max?0:Number($('frame-slider').value)+1;drawFrame();},350);}
async function runSimulation(ev){
  ev.preventDefault();const data=Object.fromEntries(new FormData(ev.currentTarget).entries());
  try{Object.keys(data).forEach(k=>data[k]=['initial','advection','time_scheme'].includes(k)?data[k]:Number(data[k]));const job=await api('/api/simulate',{method:'POST',body:JSON.stringify(data)});$('diagnostic-summary').textContent=`Queued ${job.id}`;pollJobs();}
  catch(e){$('diagnostic-summary').textContent=e.message;}
}
function compareExperiments(){
  const a=state.simulations.find(x=>x.id===$('compare-a').value),b=state.simulations.find(x=>x.id===$('compare-b').value);if(!a||!b)return;
  const keys=['max_abs_vorticity','kinetic_energy','enstrophy','divergence_rms','poisson_residual'];const da=a.run.diagnostics||{},db=b.run.diagnostics||{};
  $('simulation-compare').textContent=JSON.stringify({a:{id:a.id,complete:a.run.complete,resumed:a.run.resumed},b:{id:b.id,complete:b.run.complete,resumed:b.run.resumed},diagnostics:Object.fromEntries(keys.map(k=>[k,{a:da[k],b:db[k],delta:Number.isFinite(da[k])&&Number.isFinite(db[k])?db[k]-da[k]:null}]))},null,2);
}
function compareReports(){
  const a=state.reports[Number($('history-a').value)],b=state.reports[Number($('history-b').value)];if(!a||!b)return;
  const pick=x=>({mode:x.mode,status:x.status,commit:x.report?.artifact?.git_commit,toolchain:x.report?.artifact?.lean_toolchain_pin,target:x.report?.target,comparator:x.report?.comparator_status,exit:x.report?.action_exit_code});
  $('report-compare').textContent=JSON.stringify({earlier:pick(a),later:pick(b)},null,2);
}

$('decl-search').addEventListener('input',searchDeclarations);
$('module-select').addEventListener('change',e=>{selectedModule=e.target.value;drawDependencyGraph();loadSource(selectedModule,1);});
$('module-graph').addEventListener('click',canvasGraphClick);
$('run-verify').addEventListener('click',runVerification);
$('verify-mode').addEventListener('change',()=>{$('verify-target').disabled=!['file','module'].includes($('verify-mode').value);});
$('sim-form').addEventListener('submit',runSimulation);
$('sim-select').addEventListener('change',e=>loadSimulation(e.target.value));
$('frame-slider').addEventListener('input',drawFrame);$('zoom-slider').addEventListener('input',drawFrame);
$('metric-select').addEventListener('change',drawDiagnostics);$('plot-zoom').addEventListener('input',drawDiagnostics);
$('play-frame').addEventListener('click',togglePlayback);$('compare-runs').addEventListener('click',compareExperiments);$('compare-reports').addEventListener('click',compareReports);
window.addEventListener('resize',()=>{drawDependencyGraph();drawDiagnostics();});
refresh().catch(e=>{$('connection').textContent=`Workbench error: ${e.message}`;});
