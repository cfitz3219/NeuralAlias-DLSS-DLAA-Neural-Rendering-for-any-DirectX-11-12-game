/* Preview only. Never shipped: the installer build copies installer/ui and nothing from this folder.
   It stands where the program would be (window.chrome.webview) so the window can be looked at in a plain
   browser: a made-up library of nine games, a made-up graphics card, and results that arrive on a timer.
   make_preview.py puts this file in front of app.js in a copy of the window. */
(function(){
  "use strict";
  var listeners=[];
  function tell(m){listeners.forEach(function(f){f({data:m})})}
  function later(m,ms){setTimeout(function(){tell(m)},ms)}
  var LAUNCHERS=["Steam","Epic Games","GOG","EA app","Ubisoft Connect","Xbox app"];
  var S=[
    {id:"s:0",n:"Assassin's Creed Shadows",api:"DX12",cover:"",cav:{why:"Not tried yet on this game."},tint:356,hue0:350},
    {id:"s:1",tint:205,hue0:205,n:"Hearts of Iron IV",api:"DX11",cover:"",cav:{why:"Not tried yet on this game."},inst:{b:"e39bbca",parts:["dlss"]}},
    {id:"s:2",tint:28,hue0:28,n:"Call of Duty: WWII",api:"DX11",cover:""},
    {id:"s:3",tint:42,hue0:42,n:"Anno 1800",api:"DX11/12",cover:""},
    {id:"s:4",tint:130,hue0:130,n:"Sniper Elite 5",api:"DX12",cover:"",cav:{why:"This game has anti-cheat. Switch it off before you play."}},
    {id:"s:5",tint:275,hue0:275,n:"Sniper Elite: Resistance",api:"DX12",cover:""},
    {id:"s:6",tint:215,hue0:215,n:"Battlefield 4",api:"DX11",cover:"",block:{why:"ReShade is already in this game's folder. Remove it first."}},
    {id:"s:7",tint:48,hue0:48,n:"Total War: Pharaoh Dynasties",api:"DX11",cover:"",cav:{why:"Not tried yet on this game."}},
    {id:"s:8",tint:318,hue0:318,n:"Star Wars Battlefront II",api:"DX11",cover:"",block:{why:"This game's own anti-aliasing (TAA) can't be turned off."}}];
  function copy(v){return JSON.parse(JSON.stringify(v))}
  function find(id){for(var i=0;i<S.length;i++)if(S[i].id===id)return S[i]}
  function answer(o){
    if(o.cmd==="ready"){
      later({ev:"hello",gpu:{dlss:[1,1,0],fsr:[1,1],name:"Stand-in GPU"},build:{hash:"0000000",have:{dlss:true,fsr:true}}},10);
      LAUNCHERS.forEach(function(n,i){later({ev:"scan",launcher:n,state:"now"},40+i*60);later({ev:"scan",launcher:n,state:"done",count:i?0:S.length},80+i*60)});
      later({ev:"library",games:copy(S)},460);
    }else if(o.cmd==="sync"){later({ev:"library",games:copy(S)},300)}
    else if(o.cmd==="install"||o.cmd==="uninstall"){
      /* The first install of the Pharaoh entry fails on purpose, to show the failure screen. */
      var g=find(o.id),fail=/Pharaoh/.test(g.n)&&o.cmd==="install"&&!g._tried;g._tried=1;
      for(var i=0;i<4;i++)later({ev:"progress",id:o.id,step:i},200+i*500);
      if(fail)later({ev:"done",id:o.id,ok:false,why:"A file in the game's folder is in use.",todo:"Close the game and its launcher, then try again. Everything was put back the way it was."},1300);
      else{if(o.cmd==="install")g.inst={b:"0000000",parts:o.parts};else delete g.inst;
        later({ev:"done",id:o.id,ok:true,game:copy(g)},2300)}
    }else if(o.cmd==="bug"){later({ev:"bugdone",ok:true,id:"NA-"+Math.random().toString(36).slice(2,6).toUpperCase()},600)}
    else if(o.cmd==="savereport"){later({ev:"report",path:"Documents\\NeuralAlias-install-report.txt"},100)}
  }
  var fake={postMessage:function(text){answer(JSON.parse(text))},addEventListener:function(kind,f){if(kind==="message")listeners.push(f)}};
  if(!window.chrome)window.chrome={};
  window.chrome.webview=fake;
})();
