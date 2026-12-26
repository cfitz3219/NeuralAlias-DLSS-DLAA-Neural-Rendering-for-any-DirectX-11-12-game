/* NeuralAlias desktop installer window.
   The look and the behaviour follow the approved glass design. What differs from that design:
   the library, covers, graphics card, install state and every result come from the program (installer/app),
   and Install / Uninstall run the real install step. Nothing here is made up: without the program behind it the
   window stays on its first screen. */
(function(){
  "use strict";
  var $=function(id){return document.getElementById(id)};
  var host=window.chrome&&window.chrome.webview?window.chrome.webview:null;
  function send(o){if(host)host.postMessage(JSON.stringify(o))}

  var G=[],target=0,pos=0,raf=0,last=0,cards=[];
  var KEYS=["dlss","fsr"],NAMES={dlss:"DLSS",fsr:"FSR 3.1"};
  var PARTS={dlss:["Super Resolution","Frame Generation","Neural Rendering"],fsr:["Upscaling and Native AA","Frame Generation"]};
  var gpu={dlss:[1,1,1],fsr:[1,1]},build={hash:"",have:{dlss:true,fsr:true}};
  var win=$("win"),ring=$("ring"),stage=$("stage"),library=$("view-lib");
  var reduce=window.matchMedia&&matchMedia("(prefers-reduced-motion: reduce)").matches;
  var CHK='<svg viewBox="0 0 12 12" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"><path d="M2 6.5l2.8 2.8L10 3.5"/></svg>';
  var XS='<svg viewBox="0 0 12 12" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round"><path d="M3 3l6 6M9 3l-6 6"/></svg>';
  function esc(s){return String(s).replace(/[&<>"']/g,function(c){return{"&":"&amp;","<":"&lt;",">":"&gt;",'"':"&quot;","'":"&#39;"}[c]})}
  function key(g){return g.n.replace(/^The /i,"").toUpperCase()}

  /* ---------- cover art: the launcher's own cover when it has one, otherwise a drawn stand-in ---------- */
  function hash(s){var h=7;for(var i=0;i<s.length;i++)h=(h*31+s.charCodeAt(i))>>>0;return h}
  function rng(seed){var s=seed*9301+49297;return function(){s=(s*9301+49297)%233280;return s/233280}}
  function drawn(g){
    var seed=hash(g.id)%997,r=rng(seed+3),h=g.hue0,W=200,i=seed,kind=["ridge","dune","city","grid"][seed%4];
    var s='<svg viewBox="0 0 200 296" preserveAspectRatio="xMidYMid slice" aria-hidden="true"><defs><linearGradient id="sk'+i+'" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="hsl('+((h+30)%360)+',55%,62%)"/><stop offset="1" stop-color="hsl('+h+',45%,34%)"/></linearGradient></defs><rect width="200" height="296" fill="url(#sk'+i+')"/>';
    s+='<circle cx="'+(50+r()*100)+'" cy="'+(90+r()*50)+'" r="'+(22+r()*14)+'" fill="hsl('+((h+50)%360)+',80%,84%)" opacity=".9"/>';
    for(var L=0;L<3;L++){
      var base=150+L*38,col='hsl('+h+','+(30-L*4)+'%,'+(30-L*10)+'%)',p="M0 296";
      if(kind==="city"){var x=0;p+=" L0 "+base;while(x<W){var w=10+r()*22,t=base-10-r()*(60-L*14);p+=" L"+x+" "+t+" L"+(x+w)+" "+t;x+=w}p+=" L200 "+base}
      else if(kind==="grid"){for(var x2=0;x2<=W;x2+=25){p+=" L"+x2+" "+(base-(((x2/25+L)%2)?18:0)-r()*6)}}
      else{var amp=kind==="dune"?16:40;for(var x3=0;x3<=W;x3+=kind==="dune"?10:20){p+=" L"+x3+" "+(base-r()*amp-(kind==="dune"?Math.sin(x3/30+L)*10:0))}}
      s+='<path d="'+p+' L200 296Z" fill="'+col+'"/>';
    }
    return s+'</svg>';
  }
  function art(g){return g.cover?'<img src="'+esc(g.cover)+'" alt="" draggable="false">':drawn(g)}
  /* one colour per cover, read once: the hue the picture leans to, weighted by how colourful each part is */
  function readHue(g,img){
    try{
      var c=document.createElement("canvas");c.width=24;c.height=36;var x=c.getContext("2d");x.drawImage(img,0,0,24,36);
      var d=x.getImageData(0,0,24,36).data,sx=0,sy=0,sw=0;
      for(var i=0;i<d.length;i+=4){
        var r=d[i]/255,gg=d[i+1]/255,b=d[i+2]/255,mx=Math.max(r,gg,b),mn=Math.min(r,gg,b),dl=mx-mn;if(dl<0.08)continue;
        var h=mx===r?((gg-b)/dl)%6:mx===gg?(b-r)/dl+2:(r-gg)/dl+4;h*=Math.PI/3;
        var w=dl*(0.35+mx);sx+=Math.cos(h)*w;sy+=Math.sin(h)*w;sw+=w;
      }
      if(sw>1){var a=Math.atan2(sy,sx)*180/Math.PI;g.tint=Math.round((a+360)%360);if(G[target]===g)paint()}
    }catch(e){}
  }

  /* Fit both library columns together. The title bar and footer are outside this area.
     Leave extra height for wrapped warnings without changing size for ordinary titles. */
  function fit(){
    var area=library.parentElement;
    if(!area.clientWidth||!area.clientHeight)return;
    var height=Math.max(656,library.offsetHeight+16);
    libraryScale=Math.min(1.5,area.clientWidth/1440,area.clientHeight/height);
    library.style.setProperty("--library-scale",libraryScale);
  }

  /* ---------- carousel ---------- */
  function buildRing(){
    ring.innerHTML="";cards=[];
    G.forEach(function(g,i){
      if(g.hue0==null)g.hue0=hash(g.id)%360;
      if(g.tint==null)g.tint=(g.hue0+30)%360;
      var c=document.createElement("div");c.className="card";
      c.innerHTML='<div class="lift"><div class="face'+(g.cover?" hasimg":"")+'">'+art(g)+'<span class="inb"></span><span class="ttl">'+esc(g.n)+'</span></div><div class="shade"></div><div class="frame"></div><div class="glint"></div></div>';
      var im=c.querySelector("img");
      if(im){
        if(im.complete&&im.naturalWidth)readHue(g,im);else im.addEventListener("load",function(){readHue(g,im)});
        im.addEventListener("error",function(){g.cover="";var f=c.querySelector(".face");f.classList.remove("hasimg");im.outerHTML=drawn(g)});
      }
      c.addEventListener("click",function(){if(!dragged)go(i)});
      ring.appendChild(c);cards.push(c);
      /* not installed: the parts last installed on this game, else every part (the switches still drop what the GPU or build cannot run) */
      if(!g.sel)g.sel=g.inst?{dlss:g.inst.parts.indexOf("dlss")>=0,fsr:g.inst.parts.indexOf("fsr")>=0}:lastParts(g.id);
    });
    buildAz();
  }
  function lay(){
    for(var i=0;i<cards.length;i++){
      var d=i-pos,a=Math.abs(d),sg=d<0?-1:1,c=cards[i];
      if(a>3.6){c.style.display="none";continue}
      c.style.display="";
      var x=sg*(a<1?a*172:172+(a-1)*140),ry=-sg*Math.min(a,1)*40,z=-(a<1?a*120:120)-Math.max(0,Math.min(a,4)-1)*110;
      c.style.transform="translate3d("+x.toFixed(1)+"px,0,"+z.toFixed(1)+"px) rotateY("+ry.toFixed(2)+"deg)";
      c.style.zIndex=String(200-Math.round(a*10));
      c.style.opacity=String(Math.max(0,Math.min(1,2.75-a)));
      c.children[0].children[1].style.opacity=String(Math.min(a,3)*0.24);
      c.children[0].children[2].style.opacity=String(Math.max(0,1-a*2.2));
      c.children[0].children[3].style.opacity=String(Math.max(0,1-a*2.2));
      c.classList.toggle("sel",a<0.5);
    }
  }
  function tick(t){
    var dt=Math.min(50,t-last);last=t;
    pos+=(target-pos)*(1-Math.exp(-dt/105));
    if(Math.abs(target-pos)<0.002){pos=target;raf=0;lay();return}
    lay();raf=requestAnimationFrame(tick);
  }
  function go(i){
    if(!G.length)return;
    target=Math.max(0,Math.min(G.length-1,i));
    if(reduce){pos=target;lay()}
    else if(!raf){last=performance.now();raf=requestAnimationFrame(tick)}
    refresh();
  }
  var dragged=false,drag=null,libraryScale=1;
  stage.addEventListener("pointerdown",function(e){drag={x:e.clientX,p:pos};dragged=false});
  window.addEventListener("pointermove",function(e){
    if(!drag)return;var dx=(e.clientX-drag.x)/libraryScale;if(Math.abs(dx)>6)dragged=true;
    if(dragged){if(raf){cancelAnimationFrame(raf);raf=0}pos=Math.max(-0.4,Math.min(G.length-0.6,drag.p-dx/172));lay()}
  });
  window.addEventListener("pointerup",function(){if(!drag)return;drag=null;if(dragged){go(Math.round(pos));setTimeout(function(){dragged=false},0)}});
  stage.addEventListener("keydown",function(e){if(e.key==="ArrowLeft"){go(target-1);e.preventDefault()}if(e.key==="ArrowRight"){go(target+1);e.preventDefault()}});
  /* the wheel: one game per notch. Free-spinning wheels and touchpads send many small events, so the travel is
     added up and a step is taken at most every 110 ms; a pause clears what was left over. */
  var wAcc=0,wLast=0,wStep=0;
  stage.addEventListener("wheel",function(e){
    var d=Math.abs(e.deltaX)>Math.abs(e.deltaY)?e.deltaX:e.deltaY;if(!d)return;e.preventDefault();
    if(e.deltaMode===1)d*=40;
    var now=performance.now();if(now-wLast>250)wAcc=0;wLast=now;wAcc+=d;
    if(Math.abs(wAcc)>=100&&now-wStep>=110){go(target+(wAcc>0?1:-1));wStep=now;wAcc=0}
  },{passive:false});
  $("prev").onclick=function(){go(target-1)};$("next").onclick=function(){go(target+1)};

  /* ---------- jump to a letter ---------- */
  var az=$("az"),azBtn={};
  "ABCDEFGHIJKLMNOPQRSTUVWXYZ".split("").forEach(function(L){
    var b=document.createElement("button");b.textContent=L;b.type="button";b.onclick=function(){jump(L)};az.appendChild(b);azBtn[L]=b;
  });
  function buildAz(){for(var L in azBtn){var has=G.some(function(g){return key(g).charAt(0)===L});azBtn[L].disabled=!has;azBtn[L].setAttribute("aria-label",has?"Jump to "+L:L+", no games")}}
  function jump(L){
    var hits=[];G.forEach(function(g,i){if(key(g).charAt(0)===L)hits.push(i)});
    if(!hits.length)return false;
    var at=hits.indexOf(target);go(hits[at<0?0:(at+1)%hits.length]);return true;
  }
  stage.addEventListener("keydown",function(e){if(e.key.length===1&&/[a-z]/i.test(e.key)&&!e.ctrlKey&&!e.metaKey&&!e.altKey){if(jump(e.key.toUpperCase()))e.preventDefault()}});

  /* ---------- find a game: the carousel goes to the best match as you type; Enter goes to the next one ---------- */
  var find=$("find");
  function matches(q){
    q=q.trim().toLowerCase();if(!q)return[];
    var first=[],rest=[];
    G.forEach(function(g,i){var n=g.n.toLowerCase(),at=n.indexOf(q);if(at===0||(at>0&&/[^a-z0-9]/.test(n.charAt(at-1))))first.push(i);else if(at>0)rest.push(i)});
    return first.concat(rest);
  }
  find.addEventListener("input",function(){var m=matches(find.value);if(m.length)go(m[0])});
  find.addEventListener("keydown",function(e){
    if(e.key==="Enter"){var m=matches(find.value);if(m.length){var at=m.indexOf(target);go(m[(at+1)%m.length])}e.preventDefault()}
    else if(e.key==="Escape"){find.value="";find.blur()}
  });

  /* ---------- the switches and the bar ---------- */
  var goBtn=$("go"),tip=$("tip");
  function two(n){return(n<10?"0":"")+n}
  function runs(k){return gpu[k].map(function(v){return v&&build.have[k]?1:0})}
  function refresh(){
    if(!G.length)return;
    var g=G[target],shortWhy="";
    $("picked").textContent=g.n;$("apitag").textContent=g.api||"";
    $("idx").textContent=two(target+1)+" / "+two(G.length);$("count").textContent=G.length+(G.length===1?" game":" games");
    var cl=key(g).charAt(0);for(var L in azBtn)azBtn[L].setAttribute("aria-current",L===cl);
    var chosen=[];
    KEYS.forEach(function(k){
      var r=runs(k),any=r.some(Boolean),box=$("c-"+k);
      /* An installed game's switches stay live:
         a change of parts, or a newer build than the one in the game, is an Update. Only a game that cannot
         be installed keeps them locked: it can only be uninstalled. */
      var held=!!g.inst&&!!g.block;
      if(!any)g.sel[k]=false;
      box.disabled=!any||held;box.checked=any&&g.sel[k];
      $("l-"+k).classList.toggle("off",!any);$("l-"+k).classList.toggle("locked",held);
      if(any&&g.sel[k])chosen.push(k);
    });
    if(!g.inst&&!g.sel.dlss&&!g.sel.fsr&&!runs("dlss").some(Boolean)&&runs("fsr").some(Boolean)&&!g._fsrDefault){g._fsrDefault=1;g.sel.fsr=true;$("c-fsr").checked=true;chosen.push("fsr")}
    tip.classList.remove("show");goBtn._mode="install";goBtn._chosen=chosen;
    var had=g.inst?KEYS.filter(function(k){return g.inst.parts.indexOf(k)>=0}):[];
    var same=had.length===chosen.length&&had.every(function(k){return chosen.indexOf(k)>=0});
    var older=!!g.inst&&!!build.hash&&!!g.inst.b&&g.inst.b!==build.hash;
    var parts=function(list){return list.length?list.map(function(k){return NAMES[k]}).join(" and "):"nothing"};
    if(g.inst&&(g.block||!chosen.length||(same&&!older))){goBtn.dataset.c="uninstall";goBtn.textContent="Uninstall";goBtn._mode="uninstall";
      tip.textContent=g.block||same?"":"Nothing is ticked: Uninstall removes NeuralAlias from this game.";
      if(g.cav&&g.cav.risk)shortWhy=g.cav.why} /* an anti-cheat warning stays in sight on an installed game */
    else if(g.inst){goBtn.dataset.c=g.cav?"yellow":"green";goBtn.textContent="Update";goBtn._mode="update";
      tip.textContent=(older?"Replaces build "+g.inst.b+" ("+parts(had)+")":"Replaces "+parts(had))+" with build "+build.hash+" ("+parts(chosen)+").";
      if(g.cav)shortWhy=g.cav.why}
    else if(g.block){goBtn.dataset.c="red";goBtn.textContent="Unable to Install";tip.textContent=g.block.tip||g.block.why;shortWhy=g.block.why;goBtn._mode="none"}
    else if(!chosen.length){goBtn.dataset.c="none";goBtn.textContent="Install";tip.textContent="Please make a selection"}
    else if(g.cav){goBtn.dataset.c="yellow";goBtn.textContent="Install";tip.textContent=g.cav.tip||g.cav.why;shortWhy=g.cav.why}
    else{goBtn.dataset.c="green";goBtn.textContent="Install";tip.textContent="Ready to install "+chosen.map(function(k){return NAMES[k]}).join(" and ")+"."}
    if(tip.textContent===shortWhy)tip.textContent=""; /* the line under the bar already says it */
    var rl=$("why");rl.textContent=shortWhy;rl.dataset.c=g.inst&&g.cav&&g.cav.risk?"yellow":goBtn.dataset.c;
    $("forget").hidden=!!g.inst;
    var nInst=0;G.forEach(function(gg,i){var b=cards[i].querySelector(".inb");
      if(gg.inst){nInst++;b.style.display="";b.className="inb";b.innerHTML=CHK+"Installed"}else b.style.display="none"});
    $("instchip").textContent=nInst+" installed";$("instchip").style.display=nInst?"":"none";
    paint();
  }
  KEYS.forEach(function(k){$("c-"+k).addEventListener("change",function(){if(G[target]){G[target].sel[k]=this.checked;refresh()}})});
  /* the (i) beside each switch: what it adds, and which parts this graphics card cannot run */
  var gt=$("gtip");
  KEYS.forEach(function(k){
    var b=$("i-"+k);
    function on(){
      var r=runs(k),why=build.have[k]?"Unavailable on your GPU":"Not in this build";
      gt.innerHTML="<b>"+NAMES[k]+" adds</b>"+PARTS[k].map(function(n,i){return r[i]?"<span>"+n+"</span>":'<span class="x"><s>'+n+"</s><em>"+why+"</em></span>"}).join("");
      // Both positions are relative to the options fieldset, before the library is scaled.
      gt.style.left=(b.offsetLeft+b.offsetWidth+10)+"px";gt.style.top=(b.offsetTop-10)+"px";gt.classList.add("on");
    }
    function off(){gt.classList.remove("on")}
    b.addEventListener("pointerenter",on);b.addEventListener("pointerleave",off);b.addEventListener("focus",on);b.addEventListener("blur",off);
    b.addEventListener("click",function(e){e.preventDefault();e.stopPropagation();on()});
  });

  /* every popup locks the window behind it */
  var behind=[].slice.call(document.querySelectorAll("#win > .bar,#win > .views,#win > .foot"));
  function lock(on){behind.forEach(function(el){if(on)el.setAttribute("inert","");else el.removeAttribute("inert")})}

  goBtn.onclick=function(){
    var c=goBtn.dataset.c,g=G[target];if(!g)return;
    if(c==="red"||c==="none"||c==="busy"){tip.classList.add("show");return}
    if(goBtn._mode==="uninstall"){$("cpop-g").textContent=g.n;$("cpop").classList.add("show");lock(true);setTimeout(function(){$("cpop-no").focus({preventScroll:true})},60);return}
    if(goBtn._mode==="update"){update(g,goBtn._chosen);return}
    install(g,goBtn._chosen);
  };
  $("cpop-no").onclick=function(){$("cpop").classList.remove("show");lock(false)};
  $("cpop-yes").onclick=function(){$("cpop").classList.remove("show");lock(false);uninstall(G[target])};
  $("instchip").onclick=function(){var n=G.length;for(var k=1;k<=n;k++){var j=(target+k)%n;if(G[j].inst){go(j);return}}};
  $("sync").onclick=function(){var b=this;b.classList.remove("spin");void b.offsetWidth;b.classList.add("spin");send({cmd:"sync"})};
  $("rescan").onclick=function(){firstScan=true;send({cmd:"sync"})};
  /* Add a game: the player picks the game's program; the program checks it like any found game. */
  var wantId=null,noteT=0;
  function addNote(text,bad){[$("addnote"),$("addnote2")].forEach(function(n){n.textContent=text||"";n.classList.toggle("bad",!!bad)});clearTimeout(noteT);if(text)noteT=setTimeout(function(){addNote("")},9000)}
  $("addfolder").onclick=$("add").onclick=function(){addNote("");send({cmd:"addgame"})};
  $("forget").onclick=function(){var g=G[target];if(!g||g.inst)return;addNote(g.n+(g.added?" was removed from the list.":" was removed from the list. Add it again with the + button."));send({cmd:"forget",id:g.id})};
  $("folder").onclick=function(){if(G[target])send({cmd:"openfolder",id:G[target].id})};

  /* ---------- pages ---------- */
  var VIEWS=["lib","inst","empty","scan"],cur="scan";
  function show(v){VIEWS.forEach(function(k){$("view-"+k).classList.toggle("on",k===v)});cur=v}

  /* ---------- install and uninstall: the program reports each step as it happens ---------- */
  var STEPS=["Saving a copy of the game's own files","Adding NeuralAlias beside the game","Adding the parts you picked","Checking the result"];
  var USTEPS=["Checking the game is closed","Removing NeuralAlias files","Putting back the game's own files","Checking the folder matches how it was"];
  var PERM="Windows asks for permission";
  var job=null,mini=$("mini");
  function steps(list,at,bad){
    $("steps").innerHTML=list.map(function(x,i){var st=bad===i?"bad":i<at?"done":i===at?"now":"";return'<li class="'+st+'"><i>'+(st==="bad"?XS:CHK)+'</i>'+esc(x)+'</li>'}).join("");
  }
  function coverProgress(p){mini.style.setProperty("--install-fill",p+"%")}
  function extrasOff(){$("inote").hidden=true;$("retry").hidden=true;$("report").hidden=true;$("inst-open").hidden=true}
  function begin(g,kind,chosen){
    var box=$("view-inst").querySelector(".inst");box.classList.remove("out","failed","complete");if(kind==="uninstall")box.classList.add("out");extrasOff();
    mini.innerHTML='<div class="grey">'+art(g)+'</div><div class="fillimg">'+art(g)+'</div><div class="fline"></div>';
    var what=(chosen||[]).map(function(k){return NAMES[k]}).join(" and ");
    $("inst-h").textContent=kind==="uninstall"?"Removing NeuralAlias from "+g.n:"Adding "+what+" to "+g.n;
    $("inst-note").textContent="";$("back").disabled=true;
    job={id:g.id,g:g,kind:kind,chosen:chosen||[],list:(kind==="uninstall"?USTEPS:STEPS).slice(),at:0,over:false};
    mini.style.transition="none";coverProgress(0);void mini.offsetWidth;mini.style.transition="";
    steps(job.list,0);show("inst");
  }
  function install(g,chosen){try{localStorage.setItem("parts:"+g.id,chosen.join(","))}catch(e){}begin(g,"install",chosen);send({cmd:"install",id:g.id,parts:chosen})}
  function lastParts(id){var s=null;try{s=localStorage.getItem("parts:"+id)}catch(e){}if(s===null)return{dlss:true,fsr:true};var p=s.split(",");return{dlss:p.indexOf("dlss")>=0,fsr:p.indexOf("fsr")>=0}}
  function uninstall(g){if(!g)return;begin(g,"uninstall");send({cmd:"uninstall",id:g.id})}
  /* Update = the uninstall the program already knows, then the install, with no stop in between. The
     install starts only when the game is back to how it was; if the uninstall fails nothing more is done. */
  function update(g,chosen){if(!g)return;uninstall(g);job.then=job.upd=chosen.slice();$("inst-h").textContent="Updating NeuralAlias in "+g.n}
  function onProgress(m){
    if(!job||job.id!==m.id||job.over)return;
    if(m.perm){
      if(job.list[0]!==PERM)job.list.unshift(PERM);
      steps(job.list,0);coverProgress(8);
      $("inote").hidden=false;$("inote").className="note";$("inote-b").textContent="Choose Yes on the Windows prompt.";
      $("inote-t").textContent="This game is in a protected folder. NeuralAlias only changes this game's folder.";
      $("inst-note").textContent="If Windows says No, nothing is changed.";return;
    }
    var off=job.list[0]===PERM?1:0,i=Math.max(0,Math.min(job.list.length-1,m.step+off));
    if(i<job.at)return;
    if(off){$("inote").hidden=true;$("inst-note").textContent=""}
    job.at=i;steps(job.list,i);coverProgress((i+1)/job.list.length*100-6);
  }
  function onDone(m){
    if(!job||job.id!==m.id||job.over)return;
    var g=job.g,box=$("view-inst").querySelector(".inst");job.over=true;$("back").disabled=false;
    if(m.game)merge(m.game);
    if(m.ok){
      box.classList.add("complete");steps(job.list,job.list.length);coverProgress(100);
      if(job.kind==="uninstall"&&job.then){var next=job.then,ng=G.filter(function(x){return x.id===g.id})[0]||g;install(ng,next);job.upd=next;$("inst-h").textContent="Updating NeuralAlias in "+g.n;return}
      if(job.kind==="uninstall"){$("inst-h").textContent=g.n+" is back to how it was";$("inst-note").textContent=m.note||"Your NeuralAlias settings for this game are kept."}
      else{$("inst-h").textContent=g.n+" is ready";$("inst-open").hidden=false;$("inst-note").textContent=m.note||("Build "+build.hash+" is installed. Start the game as usual.")}
    }else{
      // Freeze the visible fill where the operation stopped.
      mini.style.setProperty("--install-fill",getComputedStyle(mini).getPropertyValue("--install-fill"));
      /* an update whose old build is already out: say so, instead of "was not changed" */
      var out=job.upd&&job.kind==="install";
      box.classList.add("failed");$("inst-h").textContent=out?"The update of "+g.n+" is not finished":g.n+" was not changed";
      steps(job.list,job.at,job.at);
      $("inote").hidden=false;$("inote").className="note bad";$("inote-b").textContent=m.why||"The step could not finish.";
      $("inote-t").textContent=out?"The old build is out and the new one is not in yet, so the game runs on its own files. Close the game and its launcher, then press Try again.":(m.todo||"Everything was put back the way it was.");
      $("retry").hidden=false;$("report").hidden=false;$("inst-note").textContent="Save a report keeps the log for us to read.";
    }
  }
  $("back").onclick=function(){if(job&&!job.over)return;job=null;show(G.length?"lib":"empty");refresh()};
  $("retry").onclick=function(){if(!job)return;var j=job;var g=G.filter(function(x){return x.id===j.id})[0]||j.g;
    /* an update that stopped goes on as an update: the removal again if that is what failed, otherwise the install */
    if(j.kind==="uninstall"){if(j.then&&g.inst)update(g,j.then);else if(j.then){install(g,j.then);job.upd=j.then}else uninstall(g)}
    else{install(g,j.chosen);job.upd=j.upd}};
  $("report").onclick=function(){send({cmd:"savereport",id:job?job.id:""})};

  /* ---------- Report a Bug ---------- */
  function bugState(){$("bug-send").disabled=!$("bug-msg").value.trim()||bugBusy}
  var bugBusy=false,bugReceipt=false,bugTimer,bugLink=$("buglink");
  function resetBugLink(){
    clearTimeout(bugTimer);bugReceipt=false;bugLink.textContent="Report a Bug";bugLink.classList.remove("failed");
  }
  function openBug(){
    if(bugBusy)return;
    var receipt=bugReceipt;
    resetBugLink();
    // A failed send keeps the typed message and the reason until the player dismisses it.
    if($("bug-err").hidden)$("bugform").reset();
    $("bugform").hidden=receipt;$("bug-done").hidden=!receipt;bugState();
    $("bpop").classList.add("show");lock(true);
    $(receipt?"bug-again":"bug-msg").focus({preventScroll:true});
  }
  function closeBug(){
    $("bpop").classList.remove("show");lock(false);$("bug-err").hidden=true;
    if(!bugBusy)bugLink.focus({preventScroll:true});
  }
  $("updlink").onclick=function(){send({cmd:"openupdate"})};
  $("buglink").onclick=openBug;$("bug-x").onclick=closeBug;$("bug-cancel").onclick=closeBug;$("bug-again").onclick=closeBug;
  $("bug-msg").addEventListener("input",bugState);
  $("bugform").addEventListener("submit",function(e){e.preventDefault();if(bugBusy)return;if(!$("bug-msg").value.trim()){$("bug-msg").focus();return}
    bugBusy=true;bugLink.disabled=true;bugLink.textContent="Sending report…";bugState();closeBug();
    send({cmd:"bug",msg:$("bug-msg").value.trim(),mail:$("bug-mail").value.trim()})});
  function onBug(m){
    if(!bugBusy)return;
    bugBusy=false;bugLink.disabled=false;bugState();
    if(m.ok){
      $("bug-id").textContent=m.id;$("bugform").reset();bugReceipt=true;
      bugLink.textContent="Report sent · "+m.id;bugTimer=setTimeout(resetBugLink,15000);
    }else{
      $("bug-err").textContent=m.why||"Delivery could not be confirmed. Please try again later.";$("bug-err").hidden=false;
      bugLink.textContent="Check report · Retry";bugLink.classList.add("failed");
    }
  }

  /* ---------- colour from the cover; the chosen game's art, frosted, behind the glass ---------- */
  var artwork=$("artbd"), backdropLayer=null, requestedCover=null, coverRequest=0, requestedHue=null;
  var reducePaletteMotion=matchMedia("(prefers-reduced-motion: reduce)");
  function fadeArtwork(layer,opacity){
    var from=Number(getComputedStyle(layer).opacity);
    layer.getAnimations().forEach(function(animation){animation.cancel()});
    layer.style.opacity=opacity;
    if(reducePaletteMotion.matches||from===opacity){
      if(opacity===0)layer.remove();
      return;
    }
    var fade=layer.animate({opacity:[from,opacity]},{duration:700,easing:"ease"});
    if(opacity===0)fade.onfinish=function(){layer.remove()};
  }
  function setBackdrop(cover){
    cover=cover||"";
    if(cover===requestedCover)return;
    requestedCover=cover;
    var request=++coverRequest;
    function reveal(next){
      if(request!==coverRequest)return;
      if(backdropLayer)fadeArtwork(backdropLayer,0);
      backdropLayer=next;
      if(next){
        artwork.appendChild(next);
        fadeArtwork(next,1);
      }
    }
    if(!cover){reveal(null);return}
    var image=new Image();
    image.alt="";
    image.src=cover;
    image.decode().then(function(){reveal(image)},function(){reveal(null)});
  }
  function setPalette(hue){
    if(hue===requestedHue)return;
    var current=Number(getComputedStyle(win).getPropertyValue("--ah"));
    // During quick navigation, take the short path from the colour already on screen.
    var delta=((hue-current)%360+540)%360-180;
    win.style.setProperty("--ah",current+delta);
    requestedHue=hue;
  }
  function paint(){
    var g=G[target];if(!g)return;
    setBackdrop(g.cover);
    setPalette(g.tint);
    var b=azBtn[key(g).charAt(0)];
    var lb=Object.values(azBtn),ci=lb.indexOf(b);
    lb.forEach(function(button,i){
      var bump=Math.max(0,1.05-Math.abs(i-ci)*0.38)*0.5;
      button.style.transform="scale("+(1+bump)+")";
      button.style.margin="0 "+(bump*9).toFixed(1)+"px";
    });
    [].forEach.call(document.querySelectorAll(".card"),function(c,i){var im=c.querySelector(".face img");var d=Math.abs(i-target);if(im)im.style.filter=d?"blur("+(d*0.9)+"px)":""});
  }
  function openWin(){win.classList.remove("opening");void win.offsetWidth;win.classList.add("opening")}

  /* ---------- first-open notes ---------- */
  var pop=$("pop"),NEVER="na-installer-notes-never",notesShown=false;
  function showPop(){pop.classList.add("show");lock(true);setTimeout(function(){$("pop-ok").focus({preventScroll:true})},60)}
  $("pop-ok").onclick=function(){pop.classList.remove("show");lock(false)};
  $("pop-never").onclick=function(){try{localStorage.setItem(NEVER,"1")}catch(e){}send({cmd:"notesnever"});pop.classList.remove("show");lock(false)};
  function notesOnce(never){
    if(notesShown)return;notesShown=true;
    try{if(localStorage.getItem(NEVER)==="1")never=true}catch(e){}
    if(!never)setTimeout(showPop,1300);
  }

  /* ---------- the window's own buttons and dragging it by its top bar ---------- */
  $("w-min").onclick=function(){send({cmd:"win",a:"min"})};
  $("w-max").onclick=function(){send({cmd:"win",a:"max"})};
  $("w-close").onclick=function(){send({cmd:"win",a:"close"})};
  var topbar=document.querySelector("#win > .bar");
  topbar.addEventListener("pointerdown",function(e){if(e.button===0&&!e.target.closest("button"))send({cmd:"win",a:"drag"})});
  topbar.addEventListener("dblclick",function(e){if(!e.target.closest("button"))send({cmd:"win",a:"max"})});
  window.addEventListener("contextmenu",function(e){if(!e.target.closest("textarea,input"))e.preventDefault()});

  /* ---------- what the program tells the window ---------- */
  /* Each hand of the search reports itself as it starts, so the list shows every place that was looked in. */
  var firstScan=true,LAUNCHERS=[],lstate={};
  function launchers(){
    $("launchers").classList.toggle("many",LAUNCHERS.length>7);
    $("launchers").innerHTML=LAUNCHERS.map(function(n){var s=lstate[n]||{};
      return'<li class="'+(s.state||"")+'"><span>'+n+'</span><em>'+(s.state==="now"?"looking…":s.state==="done"?(s.count+(s.count===1?" game":" games")):"")+'</em></li>'}).join("");
  }
  function merge(ng){for(var i=0;i<G.length;i++)if(G[i].id===ng.id){var o=G[i];ng.sel=ng.inst?null:o.sel;ng.tint=o.tint;ng.hue0=o.hue0;if(!ng.sel)ng.sel={dlss:ng.inst.parts.indexOf("dlss")>=0,fsr:ng.inst.parts.indexOf("fsr")>=0};G[i]=ng;return}}
  function setLibrary(list){
    var keep=G[target]?G[target].id:null,old={};G.forEach(function(g){old[g.id]=g});
    list.sort(function(a,b){var x=key(a),y=key(b);return x<y?-1:x>y?1:0});
    list.forEach(function(g){var o=old[g.id];if(o){g.tint=o.tint;g.hue0=o.hue0;if(!g.inst===!o.inst&&(!g.inst||g.inst.b===o.inst.b))g.sel=o.sel}});
    G=list;buildRing();
    var at=0;if(keep)G.forEach(function(g,i){if(g.id===keep)at=i});
    else{for(var i=0;i<G.length;i++)if(G[i].inst){at=i;break}}
    target=pos=at;lay();
    if(job&&!job.over)return;
    if(!G.length){show("empty");return}
    if(cur!=="inst"){show("lib");refresh()}
  }
  function pickId(id){for(var i=0;i<G.length;i++)if(G[i].id===id){wantId=null;if(cur!=="inst")show("lib");go(i);addNote(G[i].n+" is in your library.");return true}return false}
  function onMsg(m){
    if(!m||!m.ev)return;
    if(m.ev==="hello"){
      if(m.gpu)gpu=m.gpu;if(m.build)build=m.build;
      $("note-driver").style.display=m.gpu&&m.gpu.driverCurrent?"none":"";
      notesOnce(!!m.notesNever);
    }
    else if(m.ev==="scan"){if(LAUNCHERS.indexOf(m.launcher)<0)LAUNCHERS.push(m.launcher);lstate[m.launcher]={state:m.state,count:m.count||0};launchers();if(firstScan&&!G.length&&cur!=="inst")show("scan")}
    else if(m.ev==="library"){firstScan=false;setLibrary(m.games||[]);if(wantId)pickId(wantId)}
    else if(m.ev==="added"){if(m.ok){wantId=m.id;pickId(m.id)}else addNote(m.why||"That game could not be added.",true)}
    else if(m.ev==="progress")onProgress(m);
    else if(m.ev==="done")onDone(m);
    else if(m.ev==="bugdone")onBug(m);
    else if(m.ev==="report"){$("inst-note").textContent=m.path?"Report saved to "+m.path:"The report could not be saved."}
    else if(m.ev==="update"&&m.tag){var u=$("updlink");u.textContent="Update available: "+m.tag;u.title="Opens the release page in your browser";u.hidden=false}
  }
  if(host)host.addEventListener("message",function(e){onMsg(e.data)});
  window.naInstaller={receive:onMsg};

  var sizing=new ResizeObserver(fit);
  sizing.observe(library.parentElement);
  sizing.observe(library.querySelector(".right"));
  sizing.observe(library.querySelector(".top > div"));
  launchers();fit();openWin();show("scan");
  send({cmd:"ready"});
})();
