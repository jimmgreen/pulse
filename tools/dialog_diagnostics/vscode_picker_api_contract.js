'use strict';
// Offline contract only. This test does not start VS Code or assert a workbench window exists.
const fs=require('node:fs'),path=require('node:path'),vm=require('node:vm');
const [root,plugin,runtime]=process.argv.slice(2);if(!fs.existsSync(path.join(root,'fixture-owned')))throw Error('not a fixture');
const uri=p=>({scheme:'file',fsPath:path.resolve(p)}),dir=path.join(root,'chosen'),handlers=new Map(),calls=[],errors=[],events=[];let cancel=null;
const api={env:{},Uri:{file:uri},ProgressLocation:{Notification:1},workspace:{workspaceFolders:[{uri:uri(dir)}],getConfiguration:()=>({inspect:()=>({globalValue:runtime})})},window:{withProgress:(_,task)=>task({}, {get isCancellationRequested(){return false},onCancellationRequested:f=>{cancel=f;return {dispose:()=>{cancel=null;}}}}),showErrorMessage:s=>errors.push(s)},commands:{registerCommand:(n,f)=>{handlers.set(n,f);return {dispose(){}};},executeCommand:async(name,u,opts)=>calls.push({name,p:u.fsPath,opts})}};
// The *only* substituted module is the VS Code authoring API.
const file=path.join(plugin,'extension.js'),ext={exports:{}};vm.compileFunction(fs.readFileSync(file,'utf8'),['require','module','exports'],{filename:file})(n=>n==='vscode'?api:require(n),ext,ext.exports);
const phase=s=>fs.writeFileSync(path.join(root,'phase'),s);const same=(a,b)=>path.resolve(a).toLowerCase()===path.resolve(b).toLowerCase();
(async()=>{try{ext.exports.activate({asAbsolutePath:p=>path.join(plugin,p),subscriptions:[]});phase('open');await handlers.get('pulsePicker.openFiles')();let c=calls.at(-1);events.push({check:'vscode.open',passed:calls.length===1&&c.name==='vscode.open'&&same(c.p,path.join(dir,'sample.txt'))&&c.opts.preview===false&&fs.readFileSync(c.p,'utf8')==='open-file-marker'});
 phase('folder');await handlers.get('pulsePicker.openFolder')();c=calls.at(-1);events.push({check:'vscode.openFolder',passed:calls.length===2&&c.name==='vscode.openFolder'&&same(c.p,dir)&&c.opts.forceNewWindow===true});
 phase('cancel');let timer=setInterval(()=>{if(fs.existsSync(path.join(root,'request-cancel'))&&cancel){clearInterval(timer);cancel();}},40);try{await handlers.get('pulsePicker.openFiles')();}finally{clearInterval(timer);}events.push({check:'cancel-no-open',passed:calls.length===2&&errors.length===0});
 }catch(e){events.push({error:String(e.message).slice(0,140)})}finally{ext.exports.deactivate();fs.writeFileSync(path.join(root,'contract.json'),JSON.stringify({type:'VS Code API mock + real CLI and runtime',events,errors:errors.length}));}})();
