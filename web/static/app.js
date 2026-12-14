"use strict";
const $ = (selector) => document.querySelector(selector);
const wsURL = (path) => `${location.protocol === "https:" ? "wss:" : "ws:"}//${location.host}${path}`;
let socket = null, nickname = "", chatCount = 0, observer = null;
let paused = false, eventCount = 0, byteCount = 0;
const eventRows = [], blinkTimers = new Map();
const seenEvents = new Set();
const utf8Bytes = (s) => new TextEncoder().encode(s).length;
const clock = (t) => new Date(t).toLocaleTimeString("en-GB", {hour12:false});
function status(text, error=false) { $("#service-status").textContent=text; $("#service-status").classList.toggle("error",error); }
function send(command, data={}) {
  if (!socket || socket.readyState !== WebSocket.OPEN) { status("서버 연결을 확인하고 다시 접속하세요.",true); return false; }
  const spec={hello:["HELLO",data.nick,"web"],say:["SAY",data.text],post:["POST",data.title,String(data.body||"").replace(/[\r\n]+/g," ")],read:["READ",data.id],who:["WHO"],list:["LIST"],quit:["QUIT"]}[command];
  if(!spec) return false;
  socket.send(spec.map((value,index)=>index?encodeURIComponent(String(value)):value).join("\t")); return true;
}
function selectView(view) {
  document.querySelectorAll(".view").forEach(el=>el.hidden = el.id !== `view-${view}`);
  document.querySelectorAll("[data-view]").forEach(el=>el.classList.toggle("active",el.dataset.view===view));
  if(view==="users") send("who");
  if(view==="board") { $("#post-form").hidden=true; $("#post-detail").hidden=true; send("list"); }
}
function addMessage(msg) {
  const log=$("#messages"), nearBottom=log.scrollHeight-log.scrollTop-log.clientHeight<70;
  if(!chatCount) log.replaceChildren();
  const row=document.createElement("div"); row.className=`chat-message${msg.nick===nickname?" mine":""}`;
  const meta=document.createElement("div"); meta.className="chat-meta";
  const nick=document.createElement("b"); nick.textContent=msg.nick;
  const stamp=document.createElement("span"); stamp.textContent=clock(msg.time);
  meta.append(nick,stamp); const body=document.createElement("p"); body.textContent=msg.text;
  row.append(meta,body); log.append(row); chatCount++;
  if(log.children.length>120) log.firstElementChild.remove();
  if(nearBottom) log.scrollTop=log.scrollHeight;
}
function showUsers(users) {
  $("#user-count").textContent=users.length;
  $("#users").replaceChildren(...users.map(user=>{
    const row=document.createElement("div"); row.className="user-row";
    const nick=document.createElement("span"); nick.textContent=`● ${user.nick}${user.nick===nickname?" (나)":""}`;
    const source=document.createElement("small"); source.textContent=({web:"WEB / WebSocket",ie5:"IE5 / HTTP",telnet:"DOS / Telnet"})[user.source] || user.source;
    row.append(nick,source); return row;
  }));
}
function showPosts(posts) {
  $("#posts").replaceChildren();
  if(!posts.length) { const p=document.createElement("p"); p.className="empty-state"; p.textContent="아직 게시글이 없습니다. 첫 글을 남겨 보세요."; $("#posts").append(p); }
  for(const post of posts) {
    const button=document.createElement("button"); button.className="post-row";
    const title=document.createElement("b"); title.textContent=`${String(post.id).padStart(3,"0")}  ${post.title}`;
    const author=document.createElement("small"); author.textContent=`${post.nick} · ${new Date(post.time).toLocaleDateString("ko-KR")}`;
    button.append(title,author); button.addEventListener("click",()=>send("read",{id:post.id})); $("#posts").append(button);
  }
}
function showPost(post) {
  const detail=$("#post-detail"); detail.replaceChildren();
  const back=document.createElement("button"); back.className="text-button"; back.textContent="← 목록으로"; back.onclick=()=>detail.hidden=true;
  const title=document.createElement("h3"); title.textContent=post.title;
  const meta=document.createElement("small"); meta.textContent=`#${post.id} / ${post.nick} / ${clock(post.time)}`;
  const body=document.createElement("p"); body.textContent=post.body;
  detail.append(back,title,meta,body); $("#post-form").hidden=true; detail.hidden=false;
}
function serviceMessage(msg) {
  switch(msg.type) {
    case "ready": nickname=msg.nick; $("#my-nick").textContent=nickname; $("#login-view").hidden=true; $("#connected-view").hidden=false; $("#connection-state").textContent=`ONLINE / #${msg.id}`; status("CONNECTED. 같은 서버의 모든 단말과 연결되었습니다."); selectView("chat"); break;
    case "chat": addMessage(msg); break;
    case "users": showUsers(msg.users); break;
    case "posts": showPosts(msg.posts); break;
    case "post": showPost(msg); break;
    case "saved": status(`게시글 #${msg.id}을 C 서버에 저장했습니다.`); $("#post-form").reset(); $("#post-form").hidden=true; send("read",{id:msg.id}); break;
    case "ok": status("메시지를 C 서버가 처리했습니다."); break;
    case "error": status(msg.message,true); if(!$("#login-view").hidden && socket) socket.close(); break;
    case "disconnected": status("C 서버 연결이 종료되었습니다. 다시 접속하세요.",true); if(socket) socket.close(); break;
  }
}
$("#login-form").addEventListener("submit",event=>{
  event.preventDefault(); const nick=$("#nickname").value.trim();
  if(!nick || utf8Bytes(nick)>48 || /[\s|\x00-\x1f\x7f]/u.test(nick)) { status("닉네임은 공백 없이 UTF-8 48바이트 이내로 입력하세요.",true); return; }
  if(socket && socket.readyState<2) return;
  const button=$("#login-form button"); button.disabled=true;
  nickname=""; chatCount=0; $("#messages").replaceChildren(); socket=new WebSocket(wsURL("/ws"));
  socket.onopen=()=>send("hello",{nick});
  socket.onmessage=event=>serviceMessage(JSON.parse(event.data));
  socket.onerror=()=>status("C 서버에 연결할 수 없습니다.",true);
  socket.onclose=()=>{nickname="";button.disabled=false;$("#login-view").hidden=false;$("#connected-view").hidden=true;$("#connection-state").textContent="OFFLINE"; if(!$("#service-status").classList.contains("error")) status("DISCONNECTED. 접속이 종료되었습니다.");};
  status("CONNECTING. 서버에 연결하고 있습니다.");
});
$("#disconnect").onclick=()=>{send("quit");socket.close();};
document.querySelectorAll("[data-view]").forEach(button=>button.onclick=()=>selectView(button.dataset.view));
$("#refresh-users").onclick=()=>send("who");
$("#chat-form").onsubmit=event=>{event.preventDefault(); const input=$("#chat-text"),text=input.value.trim(); if(!text) return; if(utf8Bytes(text)>900) {status("메시지는 UTF-8 900바이트까지 전송할 수 있습니다.",true);return;} if(send("say",{text})) input.value="";};
$("#write-post").onclick=()=>{$("#post-detail").hidden=true;$("#post-form").hidden=false;$("#post-title").focus();};
$("#cancel-post").onclick=()=>$("#post-form").hidden=true;
$("#post-form").onsubmit=event=>{event.preventDefault();const title=$("#post-title").value.trim(),body=$("#post-body").value.trim();if(utf8Bytes(title)>180 || utf8Bytes(body)>1800) {status("제목은 180바이트, 본문은 1,800바이트 이내로 작성하세요.",true);return;}send("post",{title,body});};
function blink(selector) {
  const el=$(selector); if(!el) return; el.classList.add("active"); clearTimeout(blinkTimers.get(selector)); blinkTimers.set(selector,setTimeout(()=>el.classList.remove("active"),350));
}
function addEvent(msg) {
  const key=`${msg.time}:${msg.seq}`; if(seenEvents.has(key)) return; seenEvents.add(key);
  if(seenEvents.size>400) seenEvents.delete(seenEvents.values().next().value);
  eventCount++; if(msg.kind==="receive" || msg.kind==="send") byteCount+=msg.bytes;
  eventRows.push(msg); if(eventRows.length>100) eventRows.shift();
  if(!paused) {renderEvents();if(msg.kind==="receive"||msg.kind==="send") {blink(`[data-source="${msg.source}"]`);blink("#server-node");}}
}
function renderEvents() {
  $("#event-total").textContent=eventCount.toLocaleString(); $("#byte-total").textContent=byteCount<1024?`${byteCount} B`:`${(byteCount/1024).toFixed(1)} KB`;
  const log=$("#event-log"); log.replaceChildren(...eventRows.slice().reverse().map(msg=>{
    const row=document.createElement("div");row.className="event-row";
    const at=document.createElement("span");at.textContent=clock(msg.time);
    const kind=document.createElement("span");kind.className=`kind ${msg.kind}`;kind.textContent=({accept:"CONNECT",receive:"RECV →",send:"← SEND",login:"LOGIN",close:"CLOSE",store:"SAVE",request:"FORM",logout:"LOGOUT",expire:"EXPIRE"})[msg.kind]||msg.kind;
    const client=document.createElement("span");client.textContent=`#${msg.client} ${msg.source.toUpperCase()}`;
    const bytes=document.createElement("small");bytes.textContent=msg.bytes?`${msg.bytes} B`:"—";
    row.title=msg.detail;row.append(at,kind,client,bytes);return row;
  }));
}
$("#pause-events").onclick=()=>{paused=!paused;$("#pause-events").textContent=paused?"다시 보기 ▶":"일시정지 Ⅱ";if(!paused)renderEvents();};
function connectObserver() {
  observer=new WebSocket(wsURL("/events"));
  observer.onopen=()=>$("#observe-state").textContent="● LIVE";
  observer.onmessage=event=>{const msg=JSON.parse(event.data);if(msg.type==="events"){eventRows.length=0;seenEvents.clear();eventCount=0;byteCount=0;msg.events.forEach(addEvent);}else if(msg.type==="event")addEvent(msg);else if(msg.type==="monitor")$("#observe-state").textContent=msg.online?"● LIVE":"C 서버 대기";};
  observer.onclose=()=>{$("#observe-state").textContent="재연결 대기";setTimeout(connectObserver,3000);};
}
async function health() {try{const response=await fetch("/health",{cache:"no-store"}),data=await response.json();$("#health-dot").classList.toggle("online",!!data.c_server);$("#health-label").textContent=data.c_server?"C 서버 연결됨":"C 서버 연결 대기";}catch{$("#health-dot").classList.remove("online");$("#health-label").textContent="C 서버 연결 대기";}}
$("#terminal-clock").textContent=clock(Date.now());setInterval(()=>$("#terminal-clock").textContent=clock(Date.now()),1000);health();setInterval(health,5000);connectObserver();
let modemAudio=null, modemTimers=[];
function stopModem() { modemTimers.forEach(clearTimeout);modemTimers=[];if(modemAudio){modemAudio.close();modemAudio=null;}$("#start-modem").disabled=false; }
$("#open-modem").onclick=()=>$("#modem-dialog").showModal();
$("#close-modem").onclick=()=>$("#modem-dialog").close();
$("#modem-dialog").addEventListener("close",stopModem);
$("#start-modem").onclick=async()=>{
  stopModem(); const Audio=window.AudioContext||window.webkitAudioContext;
  if(!Audio){$("#modem-output").textContent="이 브라우저에서는 연결음 재생을 지원하지 않습니다.";return;}
  modemAudio=new Audio();await modemAudio.resume();$("#start-modem").disabled=true;
  const tones=[[350,0,.55],[440,0,.55],[697,.8,.12],[1209,.8,.12],[770,1.05,.12],[1336,1.05,.12],[852,1.3,.12],[1477,1.3,.12],[2100,1.8,.65],[1200,2.6,.3],[1800,2.9,.3],[1600,3.2,.7]];
  for(const [frequency,delay,duration] of tones){const osc=modemAudio.createOscillator(),gain=modemAudio.createGain(),start=modemAudio.currentTime+delay;osc.frequency.value=frequency;gain.gain.setValueAtTime(0,start);gain.gain.linearRampToValueAtTime(.035,start+.015);gain.gain.setValueAtTime(.035,start+duration-.015);gain.gain.linearRampToValueAtTime(0,start+duration);osc.connect(gain);gain.connect(modemAudio.destination);osc.start(start);osc.stop(start+duration);}
  $("#modem-output").textContent="ATZ\nOK\nATDT ***-****\nDIALING... [체험용]";
  modemTimers.push(setTimeout(()=>$("#modem-output").textContent+="\nCARRIER... [합성음]",1800));
  modemTimers.push(setTimeout(()=>{$("#modem-output").textContent+="\nCONNECT [시뮬레이션 완료]\n실제 서비스는 닉네임으로 접속하세요.";stopModem();},4200));
};
