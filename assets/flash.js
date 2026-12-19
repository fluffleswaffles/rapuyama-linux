// install page: the yamaflash engine behind a friendlier face
const KEngine=new URL("../yamaflash/browser/", import.meta.url);
const KTemplate=new URL("loaders/rapu-boot-template.json", KEngine);
const KModules=["https://fluffywaffles.space:8443/yamaflash/e6cfw/", new URL("../e6cfw/", import.meta.url).href];
const KRom=0x0106;
const KDevices={
	e6: {name: "Nokia E6", rm: "RM-609", pid: 0x032f, cfw: true},
	e5: {name: "Nokia E5", rm: "RM-632", pid: 0x0380, cfw: false},
	e7: {name: "Nokia E7", rm: "RM-626", pid: 0x0335, cfw: false},
};
const KParts={MCU: "Core", PPM1: "Language (ROFS2)", PPM2: "ROFS3", CNT1: "User data (C:)", ENO: "ENO"};
const KSlots=["MCU", "PPM1", "PPM2", "CNT1", "ENO"];
const KSlotIds={MCU: "slot-mcu", PPM1: "slot-ppm1", PPM2: "slot-ppm2", CNT1: "slot-cnt1", ENO: "slot-eno"};
const $=(id)=>document.getElementById(id);
const mb=(n)=>(n/1048576).toFixed(n<10485760 ? 1 : 0)+" MB";
const json=(v)=>JSON.stringify(v, (_, x)=>typeof x==="bigint" ? x.toString() : x);
const encoder=new TextEncoder();
const isWindows=()=>/^win|windows/i.test(navigator.userAgentData?.platform || navigator.platform || navigator.userAgent || "");
const isAccessDenied=(e)=>e?.cause?.name==="SecurityError" || e?.name==="SecurityError" || /access denied/i.test(e?.message ?? "");
const KWinUsbUrl=new URL("winusb.ps1", KEngine).href;
function showWinDriverHint(show){
	const el=$("win-driver-hint");
	if(el){el.hidden=!show;}
}

let clearQuarantine, requestNokiaDevice, IsiSession, dumpPm, dumpPp, restorePm, restorePp;
let backupFiles, mergeManifest, parsePm, parsePp;
let deviceProfiles, isBootProductId, phonetRoute, profileForDevice, rebootFromSymbian;
let directFlash, dumpRplBootMode, rebootFromDeadMode, buildFlashPlan;
let cookFolder, coreVersion, fetchModule, backupNormalMode, loadRapuLoaders, saveFile, selectFolderImages;

let engine=null, activeDevice=null, phone=null, fw=null, mod=null, loaders=null, template=null, controller=null, lines=[];
const modal=new bootstrap.Modal($("select-modal"));

function dev(){return KDevices[activeDevice] ?? KDevices.e6;}
function profile(){return deviceProfiles?.[activeDevice] ?? deviceProfiles?.e6;}

function log(line){
	lines.push(line);
	if(lines.length>2000){lines=lines.slice(-2000);}
	$("log").textContent=lines.join("\n");
}

function say(text){$("status").textContent=text; log("[status] "+text);}

function setAlert(id, kind, text){
	const el=$(id);
	if(!text){el.hidden=true; return;}
	el.className="alert mt-3 mb-0 alert-"+kind;
	el.textContent=text;
	el.hidden=false;
}

function progress(f){
	const p=Math.max(0, Math.min(100, Math.round(f*100)));
	$("bar").style.width=p+"%";
	$("percent").textContent=p+"%";
}

function selectedSlots(){
	const present=fw ? new Set(fw.plan.slots.map(({slot})=>slot)) : null;
	return KSlots.filter((s)=>{
		if(!$(KSlotIds[s]).checked){return false;}
		if(s==="ENO" && present && !present.has("ENO")){return false;}
		return true;
	});
}

function applyMode(mode){
	const set=(slots)=>{
		for(const s of KSlots){$(KSlotIds[s]).checked=slots.includes(s);}
	};
	if(mode==="update"){set(["MCU", "PPM1", "PPM2", "ENO"]); $("opt-core").checked=false;}
	else if(mode==="clean"){set(["MCU", "PPM1", "PPM2", "CNT1", "ENO"]); $("opt-core").checked=false;}
	else if(mode==="stock"){
		set(["MCU", "PPM1", "PPM2", "CNT1", "ENO"]);
		$("opt-core").checked=false;
		$("opt-cfw").checked=false;
	}
	else if(mode==="rofs2"){set(["PPM1"]); $("opt-core").checked=false;}
	else if(mode==="core"){
		set(["MCU"]);
		for(const id of ["opt-update", "opt-clean", "opt-stock", "opt-rofs2"]){$(id).checked=false;}
	}
}

function cfwUsable(){
	if(!dev().cfw){return false;}
	if($("opt-stock").checked || $("opt-core").checked || !$(KSlotIds.PPM1).checked){return false;}
	return Boolean(mod && fw && fw.core===mod.core);
}

function refresh(){
	const busy=Boolean(controller), dead=$("dead-mode").checked, d=dev();
	$("phone-label").textContent=d.name;
	$("fw-rm").textContent=d.rm;
	$("cfw-block").hidden=!d.cfw;

	$("phone-connect").disabled=busy || dead || !engine;
	$("dead-info").hidden=!dead;
	$("phone-state").textContent=dead ? "dead mode, the phone is picked up when you flash" :
		phone ? "connected: "+(phone.name || d.name) : "not connected";

	for(const b of document.querySelectorAll("[data-pick]")){b.disabled=busy;}
	for(const id of [
		"fw-files", "dead-mode", "opt-cfw", "opt-splash", "opt-update", "opt-clean", "opt-stock", "opt-rofs2",
		"opt-core", "opt-restart", "opt-boot-rpl", "opt-skip-backup", "confirm",
		...Object.values(KSlotIds),
	]){$(id).disabled=busy;}
	$("fw-files").disabled ||= !engine;

	$("opt-cfw").disabled ||= !cfwUsable();
	if(!cfwUsable()){$("opt-cfw").checked=false;}
	$("opt-splash").disabled ||= !$("opt-cfw").checked;
	$("cfw-version").textContent=mod ? mod.version : "";
	$("cfw-note").textContent=!mod ? "The e6cfw module couldn't be loaded." :
		$("opt-stock").checked ? "Disabled in stock revert mode." :
		$("opt-core").checked ? "Not with core only." :
		fw && fw.core!==mod.core ? "Needs core "+mod.core+", this firmware has "+(fw.core ?? "an unknown one")+"." :
		"Boot menu with Linux, and Linux updates. Patches ROFS2 (and unlocks stock core if needed).";

	const has=(s)=>!fw || fw.plan.slots.some(({slot})=>slot===s);
	$("opt-clean").disabled ||= !has("CNT1");
	$("opt-stock").disabled ||= !has("CNT1");
	$("opt-rofs2").disabled ||= !has("PPM1");
	$(KSlotIds.CNT1).disabled ||= !has("CNT1");
	$(KSlotIds.ENO).disabled ||= !has("ENO");
	if(!has("CNT1") && !busy){
		$(KSlotIds.CNT1).checked=false;
		if($("opt-clean").checked || $("opt-stock").checked){$("opt-update").checked=true; applyMode("update");}
	}

	const slots=selectedSlots();
	const missingSlots=fw ? slots.filter((s)=>!fw.plan.slots.some(({slot})=>slot===s)) : [];
	const why=!navigator.usb ? "no WebUSB in this browser" :
		!engine ? "yamaflash isn't loaded" :
		!loaders ? "flash loaders not loaded" :
		!phone && !dead ? "phone not connected" :
		!fw ? "no firmware chosen" :
		!slots.length ? "pick at least one partition" :
		missingSlots.length ? "missing "+missingSlots.map((s)=>KParts[s] ?? s).join(", ") :
		!$("confirm").checked ? "tick the box first" : "";
	$("flash").disabled=busy || Boolean(why);
	$("flash").hidden=busy;
	$("cancel").hidden=!busy;
	$("flash-hint").textContent=busy ? "" : why;

	// Backup & service buttons
	const canUsb=!busy && Boolean(engine) && Boolean(navigator.usb);
	for(const id of ["bk-full", "bk-pm", "bk-pp", "srv-info", "srv-flash"]){if($(id)){$(id).disabled=!canUsb;}}
	$("bk-rpl-dead").disabled=!canUsb || !loaders;
	$("bk-cancel").hidden=!busy;
	for(const b of document.querySelectorAll("[data-mode]")){b.disabled=!canUsb;}
	if($("srv-cancel")){$("srv-cancel").hidden=!busy;}
	const hasRs=Boolean($("rs-file").files.length);
	$("rs-file").disabled=busy;
	$("rs-confirm").disabled=busy;
	$("rs-check").disabled=busy || !hasRs;
	$("rs-write").disabled=!canUsb || !hasRs || !$("rs-confirm").checked;
}

function hasPhonet(device){
	try{phonetRoute(device); return true;}
	catch{return false;}
}

async function ensureServiceDevice({allowBoot=false}={}){
	const d=dev();
	if(phone && !isBootProductId(phone.device.productId) && hasPhonet(phone.device)){return phone.device;}
	const granted=await navigator.usb.getDevices();
	const existing=granted.find((x)=>x.vendorId===0x0421 && x.productId===d.pid)
		?? granted.find((x)=>x.vendorId===0x0421 && !isBootProductId(x.productId) && hasPhonet(x))
		?? (allowBoot ? granted.find((x)=>x.vendorId===0x0421 && x.productId===KRom) : null);
	if(existing){return existing;}
	const device=await requestNokiaDevice({});
	if(isBootProductId(device.productId)){
		if(allowBoot){return device;}
		throw new Error("the phone is in flash mode (0421:0106). Use Normal, Local, or Test mode in the Service tab to reboot it");
	}
	if(!hasPhonet(device)){throw new Error("no Nokia Phonet/PC Suite interface found (0421:"+device.productId.toString(16).padStart(4, "0")+"). Switch the phone to PC/Ovi Suite, Local, or Test mode");}
	return device;
}

async function openNormalIsi(signal){
	const device=await ensureServiceDevice();
	clearQuarantine(device);
	const activeProfile=profileForDevice(device) ?? undefined;
	const isi=await IsiSession.open(device, {profile: activeProfile, signal});
	phone={device, name: isi.phoneName};
	return {device, isi};
}

async function saveBackupSet(dumps){
	const saved=[];
	let manifest={dumps: []};
	for(const dump of dumps){
		const files=await backupFiles(dump);
		for(const f of files){saveFile(f.name, f.text ?? f.data);}
		saved.push(...files);
		manifest=mergeManifest(manifest, files.map((f)=>f.meta));
	}
	saveFile("manifest.json", encoder.encode(JSON.stringify(manifest, null, 2)+"\n"));
	return saved;
}

async function connect(){
	$("phone-error").textContent="";
	showWinDriverHint(false);
	let isi;
	try{
		const device=await requestNokiaDevice({});
		if(isBootProductId(device.productId)){throw new Error("the phone is in flash mode (0421:0106). Use Switch mode in the Service tab to reboot it, or turn on dead mode");}
		if(!hasPhonet(device)){throw new Error("no Nokia Phonet/PC Suite interface found (0421:"+device.productId.toString(16).padStart(4, "0")+"). Pick PC/Ovi Suite on the phone");}
		clearQuarantine(device);
		isi=await IsiSession.open(device, {profile: profileForDevice(device) ?? undefined});
		phone={device, name: isi.phoneName};
	}
	catch(e){
		phone=null;
		if(e.name!=="NotFoundError"){
			$("phone-error").textContent="Couldn't connect: "+e.message;
			if(isWindows() && isAccessDenied(e)){showWinDriverHint(true);}
		}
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
	const entries=await selectFolderImages($("fw-files").files);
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
		if(core){$("fw-rows").append(row("Core version", version ?? "unknown", "", dev().cfw && Boolean(mod) && version!==mod.core));}
		$("fw-summary").hidden=false;
		if(plan.warnings.length){throw new Error(plan.warnings.join("; "));}
		if(!plan.slots.length){throw new Error("no recognized firmware partitions in that folder");}
		if(!core && plan.slots.some(({slot})=>slot==="PPM1")){
			$("opt-rofs2").checked=true;
			applyMode("rofs2");
		}
		else if(!core){throw new Error("there's no core image in that folder");}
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

function selectPhone(text, {signal, dead=false, onSelect}={}){
	return new Promise((ok, fail)=>{
		const go=$("select-go"), stop=$("select-cancel");
		let triggered=false;
		const done=()=>{
			go.onclick=null;
			stop.onclick=null;
			signal.removeEventListener("abort", aborted);
			modal.hide();
		};
		const aborted=()=>{done(); fail(signal.reason);};
		signal.throwIfAborted();
		if($("status")){say(text);}
		$("select-text").textContent=text;
		$("select-steps").hidden=!dead;
		go.onclick=async ()=>{
			if(onSelect && !triggered){
				triggered=true;
				Promise.resolve().then(()=>onSelect({
					onFallback(msg){
						$("select-text").textContent=msg;
						$("select-steps").hidden=false;
					},
				})).catch(()=>{});
			}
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
	const signal=controller.signal, dead=$("dead-mode").checked;
	const chosen=selectedSlots();
	const restartMode=["local", "test", "normal"].includes($("opt-restart").value) ? $("opt-restart").value : "normal";
	const wantBootRpl=$("opt-boot-rpl").checked;
	const skipBackup=$("opt-skip-backup").checked;
	lines=[];
	$("run").hidden=false;
	$("log-box").hidden=false;
	$("result").hidden=true;
	showWinDriverHint(false);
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
		const slots=plan.slots.filter(({slot})=>chosen.includes(slot));
		const total=slots.reduce((n, s)=>n+s.bytes, 0) || 1;
		log(json({step: "selection", device: activeDevice, slots: slots.map(({slot})=>slot), restartMode, wantBootRpl, dead}));
		progress(.03);

		let device;
		if(dead){
			step="restart";
			device=await selectPhone("Put the phone into dead mode and select it.", {signal, dead: true});
		}
		else{
			let normalDevice;
			if(skipBackup){
				normalDevice=await ensureServiceDevice();
				say("normal backup skipped");
			}
			else{
				step="backup";
				say("saving a backup of the phone");
				const backupProfile=phone
					? (profileForDevice(phone.device) ?? {...profile(), normalProductId: phone.device.productId})
					: profile();
				const backup=await backupNormalMode(navigator.usb, {
					signal, profile: backupProfile,
					onStatus: (s)=>{$("status").textContent=s; log(s);},
				});
				normalDevice=backup.device;
			}
			progress(.1);
			step="restart";
			const prompt=skipBackup
				? "Click 'Select phone', the phone will restart into flash mode and appear in the list in a couple of seconds."
				: "Backup finished. Save your backup files first, then click 'Select phone', the phone will restart into flash mode and appear in the list in a couple of seconds.";
			device=await selectPhone(prompt, {
				signal,
				onSelect: async ({onFallback})=>{
					say("restarting the phone into flash mode");
					try{
						clearQuarantine(normalDevice);
						const activeProfile=profileForDevice(normalDevice) ?? {
							vendorId: 0x0421, normalProductId: normalDevice.productId, romProductId: KRom,
							modeReplyId: 0x20, symbianState: 7, route: null,
						};
						await rebootFromSymbian(normalDevice, phonetRoute(normalDevice, activeProfile), {usb: navigator.usb, signal, profile: activeProfile});
					}
					catch(e){
						if(e.name==="AbortError"){return;}
						log(json({step: "auto-restart-failed", code: e.code ?? null, message: e.message}));
						onFallback("The phone didn't restart into flash mode by itself. Put it into dead mode and select it.");
					}
				},
			});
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
					selectedSlots: chosen,
					restartMode,
					backupRpl: wantBootRpl,
					onRpl: async (rpl)=>{
						await saveBackupSet([rpl]);
						log(json({step: "rpl-saved", certs: Object.keys(rpl.certs)}));
					},
					onProgress: (r)=>{
						if(r.step!=="prepare"){log(json(r));}
						if(r.step==="rpl-backup-start"){say("backing up certificates");}
						else if(r.step==="slot"){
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
		finish("success", r.normalModeSent ? "Flashed. The phone restarted into normal mode." :
			(r.booted || r.serviceMode) ? "Flashed. The phone restarted into "+restartMode+" mode." :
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
		else{
			finish("danger", "Failed ("+step+"): "+e.message+(late ? ". Don't restart the phone, flash again." : ""));
			if(isWindows() && isAccessDenied(e)){showWinDriverHint(true);}
		}
		say("stopped");
	}
	finally{
		modal.hide();
		controller=null;
		refresh();
	}
}

function finish(kind, text){setAlert("result", kind, text);}

// --- Backup & Restore tab ---

function pmRange(){
	const start=Math.max(0, Math.min(65535, Number($("bk-pm-start").value) | 0));
	const stop=Math.max(start, Math.min(65535, Number($("bk-pm-stop").value) | 0));
	return {start, stop};
}

function rplBanks(){return $("bk-rpl-ape").checked ? ["CMT", "APE"] : ["CMT"];}

async function runTool(alertId, fn){
	if(controller){return;}
	controller=new AbortController();
	refresh();
	try{await fn(controller.signal);}
	catch(e){
		if(e.name==="AbortError"){setAlert(alertId, "secondary", "Cancelled.");}
		else if(e.name!=="NotFoundError"){setAlert(alertId, "danger", e.message);}
	}
	finally{
		modal.hide();
		controller=null;
		refresh();
	}
}

async function doBackup(kind){
	await runTool("bk-status", async (signal)=>{
		const {start, stop}=pmRange(), banks=rplBanks();
		if(kind==="rpl-dead"){
			const device=await selectPhone("Put the phone into dead mode and select it to back up certificates.", {signal, dead: true});
			setAlert("bk-status", "info", "Uploading loader and reading certificates...");
			const rpl=await dumpRplBootMode({
				device, loaders, template, usb: navigator.usb, signal, banks,
				selectDevice: ()=>selectPhone("Loader running, select the phone once more.", {signal}),
				onProgress: (r)=>{
					if(r.step==="rpl-cert"){setAlert("bk-status", "info", "Reading "+r.bank+" "+r.key+"...");}
				},
			});
			const files=await saveBackupSet([rpl]);
			setAlert("bk-status", "success", "Saved "+Object.keys(rpl.certs).length+" certificates ("+files.length+" files).");
			return;
		}
		setAlert("bk-status", "info", "Connecting to phone...");
		const {isi}=await openNormalIsi(signal);
		const dumps=[];
		try{
			if(kind==="pm" || kind==="full"){
				const pm=await dumpPm(isi, {
					start, stop, signal,
					onProgress: ({field, records})=>setAlert("bk-status", "info", "Reading PM "+field+"/"+stop+" ("+records+" records)..."),
				});
				dumps.push(pm);
			}
			if(kind==="pp" || kind==="full"){
				const pp=await dumpPp(isi, {
					first: 0, last: 254, signal,
					onProgress: ({item, items})=>setAlert("bk-status", "info", "Reading PP "+item+"/254 ("+items+" found)..."),
				});
				dumps.push(pp);
			}
		}
		finally{await isi.close().catch(()=>{});}

		const rplNote=kind==="full" ? " (RPL certificates require boot mode - use Certificates (boot mode) for a read-only dump)" : "";
		const files=await saveBackupSet(dumps);
		setAlert("bk-status", "success", "Backup saved: "+files.length+" files + manifest.json."+rplNote);
	});
}

async function doRestore(dryRun){
	await runTool("rs-status", async (signal)=>{
		const file=$("rs-file").files[0];
		if(!file){throw new Error("Choose a .pm or .pp file first.");}
		const text=await file.text();
		const isPp=/\.pp$/i.test(file.name) || /^\[Product Profile/m.test(text);
		const parsed=isPp ? parsePp(text) : parsePm(text);
		if(dryRun){
			const msg=isPp
				? "Valid PP file: "+parsed.size+" items ready."
				: "Valid PM file: "+parsed.size+" fields ("+[...parsed.values()].reduce((n, m)=>n+m.size, 0)+" records) ready.";
			setAlert("rs-status", "info", msg);
			return;
		}
		if(!window.confirm("Write "+file.name+" to your phone? Don't unplug the cable.")){return;}
		setAlert("rs-status", "info", "Connecting to phone...");
		const {isi}=await openNormalIsi(signal);
		try{
			const res=isPp
				? await restorePp(isi, parsed, {
					signal, dryRun: false, readBack: true,
					onProgress: ({item})=>setAlert("rs-status", "info", "Writing PP item "+item+"..."),
				})
				: await restorePm(isi, parsed, {
					signal, dryRun: false, readBack: true,
					onProgress: ({field, record})=>setAlert("rs-status", "info", "Writing PM ["+field+"] #"+record+"..."),
				});
			setAlert("rs-status", res.failed ? "danger" : "success",
				res.failed ? "Stopped after error ("+res.written+" written, "+res.failed+" failed)."
					: "Restored "+res.written+" entries (verified).");
		}
		finally{await isi.close().catch(()=>{});}
	});
}

// --- Service tab ---

async function readPhoneInfo(){
	await runTool("srv-status", async (signal)=>{
		setAlert("srv-status", "info", "Reading phone info...");
		const {device, isi}=await openNormalIsi(signal);
		try{
			const info=await isi.readInfo({signal});
			const rows=$("srv-rows");
			rows.replaceChildren(
				row("Model", info.phoneName ?? dev().name, "0421:"+device.productId.toString(16).padStart(4, "0")),
				row("Mode", info.mode ?? "unknown", ""),
				row("Firmware", info.swVersion ?? "unavailable", ""),
				row("IMEI", info.imei ?? "unavailable", ""),
				...(info.productCode ? [row("Product code", info.productCode, "")] : []),
			);
			$("srv-table").hidden=false;
			setAlert("srv-status", "success", "Phone info updated.");
		}
		finally{await isi.close().catch(()=>{}); clearQuarantine(device);}
	});
}

async function runDeadRebootFlow(initialDevice, mode, alertId, signal){
	if(!loaders || !template){throw new Error("Flash loaders are not loaded yet.");}
	let device=initialDevice ?? await selectPhone("Put the phone into dead mode and select it to reboot into "+mode+" mode.", {signal, dead: true});
	setAlert(alertId, "info", "Uploading RAPU loader...");
	let report;
	for(let attempt=0; ; attempt++){
		try{
			report=await rebootFromDeadMode({
				device, mode, loaders, template, usb: navigator.usb, signal,
				selectDevice: ()=>selectPhone("Loader running, select the phone once more.", {signal}),
				onProgress: (r)=>{
					if(r.step==="boot-loader"){setAlert(alertId, "info", "Uploading RAPU loader...");}
					else if(r.step==="media-poll"){setAlert(alertId, "info", "Opening ADL media session...");}
					else if(r.step==="restart-ack"){setAlert(alertId, "info", "Sent "+mode+" mode restart, waiting for phone...");}
				},
			});
			break;
		}
		catch(e){
			if(e.code!=="OPEN" || attempt>=3 || !/disconnected/i.test(e.message)){throw e;}
			device=await selectPhone("The phone disconnected while opening flash mode. Put it into dead mode and select it again.", {signal, dead: true});
		}
	}
	phone=null;
	const r=report.restart ?? {};
	if(r.flashMode){
		setAlert(alertId, "warning", "Sent "+mode+" mode restart, but the phone returned to flash mode.");
	}
	else if(r.booted || r.serviceMode){
		setAlert(alertId, "success", "Phone rebooted from dead mode into "+mode+" mode.");
	}
	else if(r.disconnected){
		setAlert(alertId, "success", "Sent "+mode+" mode restart and phone disconnected to reboot. Check its screen.");
	}
	else{
		setAlert(alertId, "info", "Sent "+mode+" mode restart command.");
	}
}

async function switchMode(mode){
	await runTool("srv-status", async (signal)=>{
		setAlert("srv-status", "info", "Switching to "+mode+" mode...");
		const device=await ensureServiceDevice({allowBoot: true});
		if(isBootProductId(device.productId)){
			await runDeadRebootFlow(device, mode, "srv-status", signal);
			return;
		}
		clearQuarantine(device);
		const activeProfile=profileForDevice(device) ?? undefined;
		const isi=await IsiSession.open(device, {profile: activeProfile, signal});
		phone={device, name: isi.phoneName};
		try{
			const reply=await isi.setMode(mode, {signal});
			setAlert("srv-status", reply.ok ? "success" : "warning",
				reply.ok ? "Switched to "+mode+" mode." : "Phone returned status "+reply.status+".");
		}
		finally{await isi.close().catch(()=>{}); clearQuarantine(device);}
	});
}

async function rebootToFlash(){
	await runTool("srv-status", async (signal)=>{
		setAlert("srv-status", "info", "Sending reboot to flash mode...");
		const device=await ensureServiceDevice();
		clearQuarantine(device);
		const activeProfile=profileForDevice(device) ?? {
			vendorId: 0x0421, normalProductId: device.productId, romProductId: KRom,
			modeReplyId: 0x20, symbianState: 7, route: null,
		};
		await rebootFromSymbian(device, phonetRoute(device, activeProfile), {usb: navigator.usb, signal, profile: activeProfile});
		phone=null;
		setAlert("srv-status", "success", "Phone is restarting into flash mode.");
	});
}

// --- Engine preload & events ---

async function load(){
	const get=(name)=>import(new URL(name, KEngine).href);
	({clearQuarantine, requestNokiaDevice}=await get("webusb.js"));
	({IsiSession, dumpPm, dumpPp, restorePm, restorePp}=await get("isi.js"));
	({backupFiles, mergeManifest, parsePm, parsePp}=await get("backup.js"));
	({deviceProfiles, isBootProductId, phonetRoute, profileForDevice, rebootFromSymbian}=await get("symbian-reboot.js"));
	({directFlash, dumpRplBootMode, rebootFromDeadMode}=await get("flash-engine.js"));
	({buildFlashPlan}=await get("flash-plan.js"));
	({cookFolder, coreVersion, fetchModule}=await get("cfwmod.js"));
	({backupNormalMode, loadRapuLoaders, saveFile, selectFolderImages}=await get("direct-ui.js"));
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
	if(!KDevices[name]){return;}
	if(activeDevice!==name){
		activeDevice=name;
		if(phone && phone.device.productId!==dev().pid){phone=null;}
		$("phone-error").textContent="";
		showWinDriverHint(false);
		setAlert("srv-status", "", "");
		$("srv-table").hidden=true;
		refresh();
	}
	for(const c of document.querySelectorAll(".device")){c.classList.toggle("picked", c.dataset.device===name);}
	$("flasher").hidden=false;
	$("flasher").scrollIntoView({behavior: "smooth", block: "start"});
}

$("no-usb").hidden=Boolean(navigator.usb);
for(const b of document.querySelectorAll("[data-pick]")){b.addEventListener("click", ()=>pick(b.dataset.pick));}
$("phone-connect").addEventListener("click", connect);
$("fw-files").addEventListener("change", pickFirmware);
$("flash").addEventListener("click", flash);
$("cancel").addEventListener("click", ()=>controller?.abort());
$("log-copy").addEventListener("click", ()=>navigator.clipboard.writeText(lines.join("\n")));
if($("win-driver-cmd")){$("win-driver-cmd").textContent="irm "+KWinUsbUrl+" | iex";}
if($("win-driver-dl")){$("win-driver-dl").href=KWinUsbUrl;}
$("win-driver-copy")?.addEventListener("click", ()=>{
	const cmd=$("win-driver-cmd")?.textContent ?? "";
	navigator.clipboard?.writeText(cmd).then(()=>{
		const b=$("win-driver-copy");
		if(b){b.textContent="Copied"; setTimeout(()=>{b.textContent="Copy";}, 1500);}
	}).catch(()=>{});
});

$("opt-update").addEventListener("change", ()=>{applyMode("update"); refresh();});
$("opt-clean").addEventListener("change", ()=>{applyMode("clean"); refresh();});
$("opt-stock").addEventListener("change", ()=>{applyMode("stock"); refresh();});
$("opt-rofs2").addEventListener("change", ()=>{applyMode("rofs2"); refresh();});
$("opt-core").addEventListener("change", ()=>{
	if($("opt-core").checked){applyMode("core");}
	else{$("opt-update").checked=true; applyMode("update");}
	refresh();
});
for(const id of Object.values(KSlotIds)){
	$(id).addEventListener("change", ()=>{
		for(const r of ["opt-update", "opt-clean", "opt-stock", "opt-rofs2"]){$(r).checked=false;}
		$("opt-core").checked=$(KSlotIds.MCU).checked && !$(KSlotIds.PPM1).checked && !$(KSlotIds.PPM2).checked && !$(KSlotIds.CNT1).checked && !$(KSlotIds.ENO).checked;
		refresh();
	});
}
for(const id of ["dead-mode", "opt-cfw", "opt-splash", "opt-restart", "opt-boot-rpl", "opt-skip-backup", "confirm", "rs-file", "rs-confirm"]){
	$(id).addEventListener("change", refresh);
}

$("bk-full").addEventListener("click", ()=>doBackup("full"));
$("bk-pm").addEventListener("click", ()=>doBackup("pm"));
$("bk-pp").addEventListener("click", ()=>doBackup("pp"));
$("bk-rpl-dead").addEventListener("click", ()=>doBackup("rpl-dead"));
$("bk-cancel").addEventListener("click", ()=>controller?.abort());
$("rs-check").addEventListener("click", ()=>doRestore(true));
$("rs-write").addEventListener("click", ()=>doRestore(false));

$("srv-info").addEventListener("click", readPhoneInfo);
for(const b of document.querySelectorAll("[data-mode]")){b.addEventListener("click", ()=>switchMode(b.dataset.mode));}
$("srv-cancel")?.addEventListener("click", ()=>controller?.abort());
$("srv-flash").addEventListener("click", rebootToFlash);

navigator.usb?.addEventListener("disconnect", (e)=>{
	if(phone && e.device===phone.device && !controller){
		phone=null;
		refresh();
	}
});
refresh();
preload();
