// install page: the yamaflash engine behind a friendlier face
const KEngine=new URL("../yamaflash/browser/", import.meta.url);
const KTemplate=new URL("loaders/rapu-boot-template.json", KEngine);
const KModules=["https://fluffywaffles.space:8443/yamaflash/e6cfw/", new URL("../e6cfw/", import.meta.url).href];
const KNormal=0x032f, KRom=0x0106;
const KParts={MCU: "Core", PPM1: "Language (ROFS2)", PPM2: "ROFS3", CNT1: "User data (C:)", ENO: "ENO"};
const $=(id)=>document.getElementById(id);
const mb=(n)=>(n/1048576).toFixed(n<10485760 ? 1 : 0)+" MB";
const json=(v)=>JSON.stringify(v, (_, x)=>typeof x==="bigint" ? x.toString() : x);

let requestNokiaDevice, IsiSession, deviceProfiles, rebootFromSymbian, symbianRoute, directFlash, buildFlashPlan;
let cookFolder, coreVersion, fetchModule, backupNormalMode, loadRapuLoaders;
let engine=null, phone=null, fw=null, mod=null, loaders=null, template=null, controller=null, lines=[];
const modal=new bootstrap.Modal($("select-modal"));

function log(line){
	lines.push(line);
	if(lines.length>2000){lines=lines.slice(-2000);}
	$("log").textContent=lines.join("\n");
}

function say(text){$("status").textContent=text; log("[status] "+text);}

function progress(f){
	const p=Math.max(0, Math.min(100, Math.round(f*100)));
	$("bar").style.width=p+"%";
	$("percent").textContent=p+"%";
}

function cfwUsable(){return Boolean(mod && fw && fw.core===mod.core) && !$("opt-core").checked;}

function refresh(){
	const busy=Boolean(controller), dead=$("dead-mode").checked;
	$("phone-connect").disabled=busy || dead || !engine;
	$("dead-info").hidden=!dead;
	$("phone-state").textContent=dead ? "dead mode, the phone is picked up when you flash" :
		phone ? "connected: "+(phone.name || "Nokia E6") : "not connected";
	for(const b of document.querySelectorAll("[data-pick]")){b.disabled=busy;}
	for(const id of ["fw-files", "dead-mode", "opt-cfw", "opt-splash", "opt-update", "opt-clean", "opt-core", "confirm"]){$(id).disabled=busy;}
	$("fw-files").disabled ||= !engine;

	$("opt-cfw").disabled ||= !cfwUsable();
	if(!cfwUsable()){$("opt-cfw").checked=false;}
	$("opt-splash").disabled ||= !$("opt-cfw").checked;
	$("cfw-version").textContent=mod ? mod.version : "";
	$("cfw-note").textContent=!mod ? "The e6cfw module couldn't be loaded." :
		$("opt-core").checked ? "Not with core only." :
		fw && fw.core!==mod.core ? "Needs core "+mod.core+", this firmware has "+(fw.core ?? "an unknown one")+"." :
		"Boot menu with Linux, and Linux updates. Patches ROFS2 (and unlocks ROFS2 in stock core if needed).";
	const uda=fw?.plan.slots.some(({slot})=>slot==="CNT1");
	$("opt-clean").disabled ||= Boolean(fw) && !uda;
	if($("opt-clean").disabled && !busy){$("opt-update").checked=true;}

	const why=!navigator.usb ? "no WebUSB in this browser" :
		!engine ? "yamaflash isn't loaded" :
		!loaders ? "flash loaders not loaded" :
		!phone && !dead ? "phone not connected" :
		!fw ? "no firmware chosen" :
		!$("confirm").checked ? "tick the box first" : "";
	$("flash").disabled=busy || Boolean(why);
	$("flash").hidden=busy;
	$("cancel").hidden=!busy;
	$("flash-hint").textContent=busy ? "" : why;
}

async function connect(){
	$("phone-error").textContent="";
	let isi;
	try{
		const device=await requestNokiaDevice({});
		if(device.productId===KRom){throw new Error("the phone is in flash mode. Restart it normally, or switch on dead mode");}
		if(device.productId!==KNormal){throw new Error("that isn't an E6 in PC Suite mode (0421:"+device.productId.toString(16).padStart(4, "0")+")");}
		isi=await IsiSession.open(device, {profile: deviceProfiles.e6});
		phone={device, name: isi.phoneName};
	}
	catch(e){
		phone=null;
		if(e.name!=="NotFoundError"){$("phone-error").textContent="Couldn't connect: "+e.message;}
	}
	finally{await isi?.close().catch(()=>{});}
	refresh();
}

function row(part, name, size, bad){
	const tr=document.createElement("tr");
	for(const [text, cls] of [[part, "text-nowrap"], [name, "small text-break"+(bad ? " text-danger" : "")], [size, "text-end text-nowrap text-muted"]]){
		const td=document.createElement("td");
		td.className=cls;
		td.textContent=text;
		tr.append(td);
	}
	return tr;
}

async function pickFirmware(){
	fw=null;
	$("fw-error").textContent="";
	$("fw-summary").hidden=true;
	$("fw-rows").replaceChildren();
	const entries=[...$("fw-files").files].filter((f)=>/\.(fpsx|fpx)$/i.test(f.name) && !/emmc|memorycard/i.test(f.name)).map((f)=>({name: f.name, blob: f}));
	refresh();
	if(!$("fw-files").files.length){return;}
	$("fw-reading").hidden=false;
	$("fw-reading").textContent="reading...";
	try{
		if(!entries.length){throw new Error("there are no .fpsx files in that folder");}
		const plan=await buildFlashPlan(entries, {onProgress: ({index, total})=>{
			if(index!==undefined){$("fw-reading").textContent="reading "+(index+1)+" of "+total+"...";}
		}});
		const core=plan.slots.find(({slot})=>slot==="MCU");
		const version=core ? await coreVersion(core.images[0].blob) : null;
		for(const s of plan.slots){
			for(const img of s.images){$("fw-rows").append(row(KParts[s.slot] ?? s.slot, img.name, mb(img.size)));}
		}
		$("fw-rows").append(row("Core version", version ?? "unknown", "", Boolean(mod) && version!==mod.core));
		$("fw-summary").hidden=false;
		if(plan.warnings.length){throw new Error(plan.warnings.join("; "));}
		if(!core){throw new Error("there's no core image in that folder");}
		const missing=plan.missing.filter((s)=>s!=="ENO");
		if(missing.length){throw new Error("the firmware is missing "+missing.map((s)=>KParts[s]).join(", "));}
		fw={entries, plan, core: version};
		if(cfwUsable() && !controller){$("opt-cfw").checked=true;}
	}
	catch(e){
		fw=null;
		$("fw-error").textContent=e.message;
	}
	finally{$("fw-reading").hidden=true; refresh();}
}

function delay(ms, signal){
	return new Promise((ok, fail)=>{
		const t=setTimeout(ok, ms);
		signal?.addEventListener("abort", ()=>{clearTimeout(t); fail(signal.reason);}, {once: true});
	});
}

function selectPhone(text, {signal, dead=false}={}){
	return new Promise((ok, fail)=>{
		const go=$("select-go"), stop=$("select-cancel");
		const done=()=>{
			go.onclick=null;
			stop.onclick=null;
			signal.removeEventListener("abort", aborted);
			modal.hide();
		};
		const aborted=()=>{done(); fail(signal.reason);};
		signal.throwIfAborted();
		say(text);
		$("select-text").textContent=text;
		$("select-steps").hidden=!dead;
		go.onclick=async ()=>{
			try{
				const device=await requestNokiaDevice({productId: KRom});
				done();
				ok(device);
			}
			catch(e){if(e.name!=="NotFoundError"){done(); fail(e);}}
		};
		stop.onclick=()=>controller?.abort();
		signal.addEventListener("abort", aborted, {once: true});
		modal.show();
	});
}

async function flash(){
	controller=new AbortController();
	const signal=controller.signal, dead=$("dead-mode").checked, coreOnly=$("opt-core").checked;
	const clean=$("opt-clean").checked && !coreOnly;
	lines=[];
	$("run").hidden=false;
	$("log-box").hidden=false;
	$("result").hidden=true;
	$("bar").classList.remove("bg-success", "bg-danger");
	progress(0);
	refresh();
	let step="prepare";
	try{
		let entries=fw.entries, plan=fw.plan;
		if($("opt-cfw").checked){
			const c=await cookFolder(entries, mod, {keep: $("opt-splash").checked ? ["splash"] : [], signal, onStatus: say});
			log(json({step: "cfw", core: c.core, coreUnlocked: Boolean(c.coreUnlocked), added: c.report.added, replaced: c.report.replaced, kept: c.report.kept, previous: c.report.previous}));
			entries=c.entries;
			say("checking the cooked firmware");
			plan=await buildFlashPlan(entries, {signal});
		}
		const slots=plan.slots.filter(({slot})=>coreOnly ? slot==="MCU" : clean || slot!=="CNT1");
		const total=slots.reduce((n, s)=>n+s.bytes, 0) || 1;
		log(json({step: "selection", slots: slots.map(({slot})=>slot), coreOnly, clean, dead}));
		progress(.03);

		let device;
		if(dead){
			step="restart";
			device=await selectPhone("Put the phone into dead mode and select it.", {signal, dead: true});
		}
		else{
			step="backup";
			say("saving a backup of the phone");
			const backup=await backupNormalMode(navigator.usb, {signal, onStatus: (s)=>{$("status").textContent=s; log(s);}});
			progress(.1);
			step="restart";
			say("restarting the phone into flash mode");
			try{
				await rebootFromSymbian(backup.device, symbianRoute(backup.device), {usb: navigator.usb, signal});
				await delay(2000, signal);
				device=await selectPhone("The phone is restarting into flash mode. Select it again.", {signal});
			}
			catch(e){
				if(e.name==="AbortError"){throw e;}
				log(json({step: "auto-restart-failed", code: e.code ?? null, message: e.message}));
				device=await selectPhone("The phone didn't restart into flash mode by itself. Put it into dead mode and select it.", {signal, dead: true});
			}
		}
		progress(.12);

		step="loader";
		say("uploading the flash loader");
		let report, written=0;
		for(let attempt=0; ; attempt++){
			try{
				report=await directFlash({
					device, plan, packageEntries: entries, loaders, template, usb: navigator.usb, signal,
					selectDevice: ()=>selectPhone("The flash loader is running and the phone came back. Select it once more.", {signal}),
					skipUda: !clean, coreOnly,
					onProgress: (r)=>{
						if(r.step!=="prepare"){log(json(r));}
						if(r.step==="slot"){
							step="write";
							say("writing "+(KParts[r.slot] ?? r.slot).toLowerCase());
						}
						else if(r.step==="program"){
							written+=r.bytes;
							progress(.15+.83*written/total);
						}
						else if(r.step==="status"){say("checking "+(KParts[r.slot] ?? r.slot).toLowerCase());}
						else if(r.step==="restart-ack"){step="reboot"; say("restarting the phone");}
					},
				});
				break;
			}
			catch(e){
				if(e.code!=="OPEN" || attempt>=5 || !/disconnected/i.test(e.message)){throw e;}
				log(json({step: "open-retry", attempt: attempt+1, message: e.message}));
				await delay(1000, signal);
				device=await selectPhone("The phone disconnected while opening flash mode. Select it again.", {signal});
			}
		}
		progress(1);
		$("bar").classList.add("bg-success");
		log(json({step: "done", slots: report.slots, written: report.written.length, restart: report.restart}));
		const r=report.restart ?? {};
		finish("success", r.booted ? "Flashed. The phone has restarted." :
			r.flashMode ? "Flashed, but the phone stayed in flash mode. Take the battery out and start it again." :
			"Flashed. The phone disconnected to restart, check its screen.");
		say("done");
	}
	catch(e){
		$("bar").classList.add("bg-danger");
		log(json({step: "failed", phase: step, name: e.name, code: e.code ?? null, message: e.message, cause: e.cause?.message ?? null}));
		log(String(e.stack ?? e));
		const late=["write", "reboot"].includes(step);
		if(e.name==="AbortError"){finish("secondary", late ? "Cancelled while writing. Flash again before restarting the phone." : "Cancelled, nothing was written.");}
		else{finish("danger", "Failed ("+step+"): "+e.message+(late ? ". Don't restart the phone, flash again." : ""));}
		say("stopped");
	}
	finally{
		modal.hide();
		controller=null;
		refresh();
	}
}

function finish(kind, text){
	$("result").className="alert mt-3 mb-0 alert-"+kind;
	$("result").textContent=text;
	$("result").hidden=false;
}

async function load(){
	const get=(name)=>import(new URL(name, KEngine).href);
	({requestNokiaDevice}=await get("webusb.js"));
	({IsiSession}=await get("isi.js"));
	({deviceProfiles, rebootFromSymbian, symbianRoute}=await get("symbian-reboot.js"));
	({directFlash}=await get("flash-engine.js"));
	({buildFlashPlan}=await get("flash-plan.js"));
	({cookFolder, coreVersion, fetchModule}=await get("cfwmod.js"));
	({backupNormalMode, loadRapuLoaders}=await get("direct-ui.js"));
	engine=true;
}

async function preload(){
	try{await load();}
	catch(e){
		$("loaders").textContent="yamaflash failed to load: "+e.message;
		refresh();
		return;
	}
	(async ()=>{
		for(const base of KModules){
			try{mod=await fetchModule(base); return;}
			catch(e){log("e6cfw module from "+base+": "+e.message);}
		}
	})().finally(refresh);
	try{
		template=await fetch(KTemplate).then((r)=>{
			if(!r.ok){throw new Error("no boot template ("+r.status+")");}
			return r.json();
		});
		loaders=await loadRapuLoaders(template);
		$("loaders").textContent="";
	}
	catch(e){
		loaders=null;
		$("loaders").textContent="Couldn't load the flash loaders: "+e.message;
	}
	refresh();
}

function pick(name){
	for(const c of document.querySelectorAll(".device")){c.classList.toggle("picked", c.dataset.device===name);}
	$("flasher").hidden=name!=="e6";
	$("flasher").scrollIntoView({behavior: "smooth", block: "start"});
}

$("no-usb").hidden=Boolean(navigator.usb);
for(const b of document.querySelectorAll("[data-pick]")){b.addEventListener("click", ()=>pick(b.dataset.pick));}
$("phone-connect").addEventListener("click", connect);
$("fw-files").addEventListener("change", pickFirmware);
$("flash").addEventListener("click", flash);
$("cancel").addEventListener("click", ()=>controller?.abort());
$("log-copy").addEventListener("click", ()=>navigator.clipboard.writeText(lines.join("\n")));
for(const id of ["dead-mode", "opt-cfw", "opt-splash", "opt-update", "opt-clean", "opt-core", "confirm"]){$(id).addEventListener("change", refresh);}
navigator.usb?.addEventListener("disconnect", (e)=>{
	if(phone && e.device===phone.device && !controller){
		phone=null;
		refresh();
	}
});
refresh();
preload();
