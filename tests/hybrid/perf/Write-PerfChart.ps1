#Requires -Version 7.2
param([Parameter(Mandatory)][string]$Directory)
$ErrorActionPreference='Stop'
$report=Get-Content -LiteralPath "$Directory/report.json" -Raw | ConvertFrom-Json -AsHashtable
$compact=@(foreach ($r in $report.results) {
    [ordered]@{ scene=$r.scene; mode=$r.mode; round=$r.round; fps=$r.frame.fps; low=$r.frame.low1
        p95=$r.frame.p95Ms; p99=$r.frame.p99Ms; gpu=$r.profile.gpuMs.total.mean
        top=$r.profile.gpuRank[0]; topMs=$r.profile.gpuMs[$r.profile.gpuRank[0]].mean
        dlss=$(if ($r.profile.gpuMs.Contains('DLSS')) { $r.profile.gpuMs.DLSS.mean }); seconds=$r.frame.seconds }
})
$json=ConvertTo-Json -InputObject $compact -Compress -EscapeHandling EscapeHtml
@'
<!doctype html><html lang="zh-CN"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Hybrid 实机采样</title>
<style>
body{margin:0;color:var(--foreground,CanvasText);font:14px/1.5 var(--font-sans,system-ui,sans-serif);font-variant-numeric:tabular-nums}
main{max-width:940px;margin:auto}nav,header,.key{display:flex;gap:8px;flex-wrap:wrap;align-items:center}
header{justify-content:space-between;margin-bottom:10px}button{cursor:pointer;font:inherit;font-size:12px;color:inherit;background:none;border:1px solid var(--border,#9997);border-radius:6px;padding:4px 8px}
button[aria-pressed=true]{background:var(--secondary,#8882);font-weight:650;border-color:currentColor}
.key,footer{font-size:12px;color:var(--muted-foreground,GrayText)}.key{gap:15px;margin-bottom:6px}
i{display:inline-block;height:9px;width:9px;margin-right:5px;border-radius:2px}
.Native{background:var(--chart-1,#247dba)}.Quality{background:var(--chart-2,#009b81)}
.DlaaSR{background:var(--chart-3,#008973)}.DlaaRR{background:var(--chart-4,#9355ba)}.QualityRR{background:var(--chart-5,#d98219)}
.scene{display:grid;grid-template-columns:72px 1fr;align-items:center;border-top:1px solid var(--border,#8884);padding:6px 0}
.row{display:flex;align-items:center;height:21px;font-size:12px;gap:6px}.bar{height:10px;border-radius:2px}
footer{margin-top:8px}strong{font-size:14px}#note{margin-top:4px;font-size:12px}
</style>
<main><header><strong id="unit"></strong><nav aria-label="指标"></nav></header>
<div class="key"><span><i class="Native"></i>原生 1080p</span><span><i class="Quality"></i>DLSS 质量 SR</span>
<span><i class="DlaaSR"></i>DLAA SR</span><span><i class="DlaaRR"></i>DLAA RR</span>
<span><i class="QualityRR"></i>DLSS 质量 RR</span><span>RD 12 · FG 关闭</span></div>
<div id="rows"></div><div id="note"></div><footer id="foot"></footer></main>
<script>
const data=__DATA__;
for(const icon of document.querySelectorAll('.key i')){
  if(!data.some(r=>r.mode===icon.className))icon.parentElement.remove();
}
const titles={coast:'海岸',forest:'森林 · 晴',rain:'森林 · 雨',thunder:'森林 · 雷',nether:'下界',end:'末地'};
const metrics={fps:'平均 FPS',low:'1% Low',p95:'P95',p99:'P99',gpu:'GPU'};
const el=(tag,parent,txt,cls)=>{const e=document.createElement(tag);e.textContent=txt||'';e.className=cls||'';parent.append(e);return e};
const rows=document.querySelector('#rows'),nav=document.querySelector('nav');
function show(k){
  const rate=k==='fps'||k==='low', unit=rate?' FPS':' ms';
  document.querySelector('#unit').textContent=metrics[k]+(rate?' · 越高越好':' 帧时 (ms) · 越低越好');
  rows.replaceChildren();
  const median=v=>{v.sort((a,b)=>a-b);return (v[(v.length-1)>>1]+v[v.length>>1])/2};
  const max=Math.max(...data.map(r=>r[k]));
  for(const s of new Set(data.map(r=>r.scene))){
    const scene=el('div',rows,'','scene');el('span',scene,titles[s]||s);const bars=el('div',scene);
    for(const mode of ['Native','Quality','DlaaSR','DlaaRR','QualityRR']){
      const list=data.filter(r=>r.scene===s&&r.mode===mode);if(!list.length)continue;
      const v=median(list.map(r=>r[k])),row=el('div',bars,'','row');
      const bar=el('div',row,'','bar '+mode);bar.style.width='calc((100% - 56px) * '+(v/max)+')';
      el('span',row,v.toFixed(rate?1:2));row.setAttribute('aria-label',mode+' '+v.toFixed(2)+unit);
      row.title=list.map(r=>'#'+r.round+'  '+r.top+' '+r.topMs.toFixed(2)+' ms'+(r.dlss?'  DLSS '+r.dlss.toFixed(2)+' ms':'')).join('\n');
    }
  }
  for(const b of nav.children)b.setAttribute('aria-pressed',b.dataset.key===k);
  document.querySelector('#note').textContent=k==='gpu'?'GPU 值来自完整的 60 帧计时窗口，悬停可查看开销最大的阶段。':'悬停可查看该场景开销最大的 GPU 阶段。';
}
for(const [k,v] of Object.entries(metrics)){const b=el('button',nav,v);b.dataset.key=k;b.onclick=()=>show(k)}
document.querySelector('#foot').textContent='Hybrid · 固定机位 · 每段约 '+Math.round(Math.min(...data.map(r=>r.seconds)))+' 秒 · '+(data.some(r=>r.round>1)?'各轮中位数':'单轮采样');
show('fps');
</script></html>
'@.Replace('__DATA__',$json) | Set-Content -LiteralPath "$Directory/perf.html"
