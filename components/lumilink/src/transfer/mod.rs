pub mod wire;
pub mod storage;
use serde::Serialize;
use std::path::PathBuf;
#[derive(Debug)]
pub enum FileCommand {
    Queue(Vec<PathBuf>),
    Accept {
        id: String,
        target: PathBuf
    },
    Reject {
        id: String
    },
    Cancel {
        id: String
    },
    Retry {
        id: String
    }
}
#[derive(Clone, Serialize, Default, PartialEq)]
pub struct Snapshot {
    pub session: Option<String>,
    pub supported: bool,
    pub tasks: Vec<TaskView>
}
#[derive(Clone, Serialize, PartialEq)]
pub struct TaskView {
    pub id: String,
    pub name: String,
    pub size: Option<u64>,
    pub direction: String,
    pub state: String,
    pub bytes: u64,
    pub detail: String,
    pub path: Option<String>
}
#[cfg(test)] mod policy_tests {
    use super::*;
    fn engine()->Engine {
        Engine::new("AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA".into(),"synthetic-pin".into(),true,PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("target/test-state").join(format!("policy-{}",crate::auth::random_id(8))).join("journal")).0
    }
    fn target(e:&Engine)->PathBuf {
        let dir=e.journal.parent().unwrap();
        std::fs::create_dir_all(dir).unwrap();
        dir.join("synthetic-only.txt")
    }
    fn channel(e:&mut Engine)->mpsc::Receiver<WorkerEvent>{
        let(tx,rx)=mpsc::channel(32);
        e.worker_tx=tx;
        rx
    }
    async fn prepare(e:&mut Engine,rx:&mut mpsc::Receiver<WorkerEvent>){
        let event=rx.recv().await.unwrap();
        e.worker(event);
    }
    fn offer(id:&str)->crate::protocol::Message {
        crate::protocol::Message::FileOffer {
            session:"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA".into(),
            id:id.into(),
            sender:crate::protocol::Origin::Android,
            name:"synthetic.txt".into(),
            size:Some(0)
        }
    }
    #[tokio::test] async fn consent_pin_session_and_one_shot_ticket_are_required() {
        let mut e=engine();
        let mut rx=channel(&mut e);
        let id=crate::auth::random_id(16);
        e.control(offer(&id)).unwrap();
        assert!(e.claim("synthetic-pin",&e.session.clone(),&id,&crate::auth::random_id(32)).is_err());
        e.command(FileCommand::Accept{
            id:id.clone(),target:target(&e)
        }).unwrap();
        prepare(&mut e,&mut rx).await;
        let ticket=e.tasks[0].ticket.as_ref().unwrap().0.clone();
        assert!(e.claim("wrong-pin",&e.session.clone(),&id,&ticket).is_err());
        assert!(e.claim("synthetic-pin","BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB",&id,&ticket).is_err());
        e.claim("synthetic-pin",&e.session.clone(),&id,&ticket).unwrap();
        assert!(e.claim("synthetic-pin",&e.session.clone(),&id,&ticket).is_err());
    }
    #[tokio::test] async fn terminal_cancel_and_ticket_expiry_cannot_be_replayed() {
        let mut e=engine();
        let mut rx=channel(&mut e);
        let id=crate::auth::random_id(16);
        e.control(offer(&id)).unwrap();
        e.command(FileCommand::Accept{
            id:id.clone(),target:target(&e)
        }).unwrap();
        prepare(&mut e,&mut rx).await;
        let ticket=e.tasks[0].ticket.as_ref().unwrap().0.clone();
        e.tasks[0].ticket.as_mut().unwrap().1=std::time::Instant::now()-std::time::Duration::from_secs(31);
        assert!(e.claim("synthetic-pin",&e.session.clone(),&id,&ticket).is_err());
        e.tick();
        assert_eq!(e.tasks[0].view.state,"failed");
        e.control(crate::protocol::Message::FileCancel{
            session:e.session.clone(),id:id.clone(),reason:"cancelled".into()
        }).unwrap();
        assert_eq!(e.tasks[0].view.state,"failed");
        assert!(e.control(crate::protocol::Message::FileDecision{
            session:e.session.clone(),id:crate::auth::random_id(16),accept:true
        }).is_err());
    }
    #[test] fn per_direction_limits_and_history_are_bounded() {
        let mut e=engine();
        for _ in 0..16 {
            e.control(offer(&crate::auth::random_id(16))).unwrap();
        }
        assert!(e.control(offer(&crate::auth::random_id(16))).is_ok());
        assert_eq!(e.tasks.len(),16);
        for _ in 0..80 {
            let id=e.tasks.iter().find(|t|!terminal(&t.view.state)).map(|t|t.view.id.clone());
            if let Some(id)=id {
                e.command(FileCommand::Reject{
                    id
                }).unwrap();
            } else {
                e.control(offer(&crate::auth::random_id(16))).unwrap();
            }
        }
        assert!(e.tasks.iter().filter(|t|terminal(&t.view.state)).count()<=40);
    }
    #[tokio::test]
    async fn short_capacity_rejects_the_whole_selected_batch() {
        let mut engine = engine();
        let target = target(&engine);
        for _ in 0..15 {
            engine.add(crate::auth::random_id(16), "queued.txt".into(), Some(1), "send", Some(target.clone()));
        }
        assert!(engine.command(FileCommand::Queue(vec![target.clone(), target])).is_err());
        assert_eq!(engine.pending_sources, 0);
        assert_eq!(engine.count("send"), 15);
    }

    #[tokio::test]
    async fn same_size_replacement_is_rejected_before_file_bytes() {
        use tokio::io::AsyncReadExt;
        let mut engine = engine();
        let mut events = channel(&mut engine);
        let file = target(&engine);
        let replacement = file.with_extension("other");
        std::fs::write(&file, b"alpha").unwrap();
        std::fs::write(&replacement, b"bravo").unwrap();
        engine.command(FileCommand::Queue(vec![file.clone()])).unwrap();
        prepare(&mut engine, &mut events).await;
        let id = engine.tasks[0].view.id.clone();
        let session = engine.session.clone();
        std::fs::rename(&replacement, &file).unwrap();
        engine.control(Message::FileDecision { session: session.clone(), id: id.clone(), accept: true }).unwrap();
        engine.tick();
        let ticket = engine.tasks[0].ticket.as_ref().unwrap().0.clone();
        let (mut peer, stream) = tokio::io::duplex(4096);
        engine.open("synthetic-pin", Message::FileOpen { version: 1, session, id, ticket }, stream).unwrap();
        assert!(matches!(crate::protocol::read_limited(&mut peer, wire::MAX_JSON).await.unwrap(), Message::FileDataReady { .. }));
        let body = tokio::time::timeout(std::time::Duration::from_secs(2), peer.read_u32()).await.unwrap();
        assert!(body.is_err(), "data writer sent bytes from the replacement file");
    }
    #[tokio::test] async fn cancelling_worker_retains_direction_slot_until_cleanup_finishes() {
        let mut e=engine();
        let mut rx=channel(&mut e);
        let first=crate::auth::random_id(16);
        let second=crate::auth::random_id(16);
        for id in [&first,&second]{
            e.control(offer(id)).unwrap();
            e.command(FileCommand::Accept{
                id:id.clone(),target:target(&e)
            }).unwrap();
        }
        prepare(&mut e,&mut rx).await;
        let ticket=e.tasks[0].ticket.as_ref().unwrap().0.clone();
        e.claim("synthetic-pin",&e.session.clone(),&first,&ticket).unwrap();
        let staged=e.tasks[0].sink.take();
        e.command(FileCommand::Cancel{
            id:first.clone()
        }).unwrap();
        assert_eq!(e.tasks[1].view.state,"waiting","new worker must wait for old worker cleanup");
        drop(staged);
        e.worker(WorkerEvent::Finished{
            id:first,result:Err("cancelled".into())
        });
        prepare(&mut e,&mut rx).await;
        assert_eq!(e.tasks[1].view.state,"connecting");
    }
    #[tokio::test] async fn committed_receive_is_final_when_control_disconnect_wins_worker_event_race() {
        let mut e=engine();
        let mut rx=channel(&mut e);
        let id=crate::auth::random_id(16);
        e.control(offer(&id)).unwrap();
        e.command(FileCommand::Accept{
            id:id.clone(),target:target(&e)
        }).unwrap();
        prepare(&mut e,&mut rx).await;
        let saved=target(&e);
        e.tasks[0].cancel.commit(||Ok(Summary{
            bytes:0,sha256:"0".repeat(64),path:Some(saved)
        })).unwrap();
        let snapshot=e.disconnect();
        assert_eq!(snapshot.tasks[0].state,"completed");
        assert!(snapshot.tasks[0].path.is_some());
    }
    #[test] fn cancellation_never_blocks_control_while_final_commit_is_in_progress() {
        let cancel=Cancellation::new();
        let guard=cancel.lock.lock().unwrap();
        let other=cancel.clone();
        let(tx,rx)=std::sync::mpsc::channel();
        let worker=std::thread::spawn(move||tx.send(other.cancel()).unwrap());
        let outcome=rx.recv_timeout(Duration::from_millis(100));
        drop(guard);
        worker.join().unwrap();
        assert_eq!(outcome.ok(),Some(false),"commit is already serialized; control must keep responding");
    }
}
use anyhow::{
    Result,
    ensure,
    bail,
    Context
};
use crate::{
    auth::random_id,
    protocol::{
        Message,
        Origin
    }
};
use std::{
    collections::VecDeque,
    sync::{
        Arc,
        Mutex,
        atomic::{
            AtomicU8,
            Ordering
        }
    },
    time::{
        Duration,
        Instant
    }
};
use tokio::sync::{
    mpsc,
    watch
};
pub const CONSENT_TIMEOUT:Duration=Duration::from_secs(120);
pub const TICKET_TIMEOUT:Duration=Duration::from_secs(30);
pub const PROGRESS_TIMEOUT:Duration=Duration::from_secs(60);
pub const RESULT_TIMEOUT:Duration=Duration::from_secs(60);

trait StagedCleanup {
    fn cleanup_staged(&mut self) -> Result<()>;
}
impl StagedCleanup for storage::Part {
    fn cleanup_staged(&mut self) -> Result<()> { self.cleanup() }
}

async fn write_data_ready<S, T>(
    stream: &mut S,
    id: &str,
    cancel: &Cancellation,
    sink: &mut Option<T>,
) -> Result<()>
where
    S: tokio::io::AsyncWrite + Unpin,
    T: StagedCleanup,
{
    let ready = cancel.io(async {
        crate::protocol::write(stream, &Message::FileDataReady { id: id.into() }).await
    }).await;
    if let Err(error) = ready {
        // receive_part has not taken ownership yet. Report cleanup failure now
        // rather than relying on Part::drop's best-effort cleanup fallback.
        if let Some(sink) = sink.as_mut() {
            if let Err(cleanup) = sink.cleanup_staged() {
                bail!("io_error: {cleanup:#}; transfer: {error:#}");
            }
        }
        return Err(error);
    }
    Ok(())
}
#[derive(Clone)] pub struct Cancellation {
    phase:Arc<AtomicU8>,
    lock:Arc<Mutex<()>>,
    signal:watch::Sender<bool>,
    saved:Arc<Mutex<Option<Summary>>>
}
impl Cancellation {
    fn new()->Self {
        let (signal,_)=watch::channel(false);
        Self{
            phase:Arc::new(AtomicU8::new(0)),
            lock:Arc::new(Mutex::new(())),
            signal,
            saved:Arc::new(Mutex::new(None))
        }
    }
    pub fn cancel(&self)->bool {
        let Ok(_lock)=self.lock.try_lock()else{
            return false;
        };
        if self.phase.compare_exchange(0,1,Ordering::SeqCst,Ordering::SeqCst).is_ok(){
            self.signal.send_replace(true);
            true
        } else{
            false
        }
    }
    pub fn cancelled(&self)->bool{
        self.phase.load(Ordering::SeqCst)==1
    }
    pub fn commit(&self,operation:impl FnOnce()->Result<Summary>)->Result<Summary>{
        let _lock=self.lock.lock().unwrap();
        ensure!(!self.cancelled(),"cancelled");
        let result=operation()?;
        *self.saved.lock().unwrap()=Some(result.clone());
        self.phase.store(2,Ordering::SeqCst);
        Ok(result)
    }
    pub async fn io<T>(&self, operation:impl std::future::Future<Output=Result<T>>)->Result<T>{
        let mut rx=self.signal.subscribe();
        ensure!(!self.cancelled(),"cancelled");
        tokio::select! {
            biased;
            _=rx.changed()=>bail!("cancelled"),
            value=tokio::time::timeout(PROGRESS_TIMEOUT,operation)=>value.context("timeout")?
        }
    }
}
struct Task {
    sink:Option<storage::Part>,
    worker_running:bool,
    view:TaskView,
    source:Option<PathBuf>,
    source_stamp: Option<wire::SourceStamp>,
    target:Option<PathBuf>,
    accepted:bool,
    ticket:Option<(String,Instant)>,
    cancel:Cancellation,
    at:Instant,
    digest:Option<String>,
    remote:Option<(bool,u64,Option<String>,Option<String>)>
}
impl Task {
    fn state(&mut self,state:&str,detail:&str){
        self.view.state=state.into();
        self.view.detail=detail.into();
        self.at=Instant::now();
        if terminal(state){
            self.ticket=None;
        }
    }
}
pub fn terminal(state:&str)->bool {
    matches!(state,"completed"|"cancelled"|"rejected"|"failed"|"unconfirmed")
}
#[derive(Clone)] pub struct Summary {
    pub bytes:u64,
    pub sha256:String,
    pub path:Option<PathBuf>
}
pub enum WorkerEvent {
    SinkPrepared{
        id:String,
        result:std::result::Result<storage::Part,
        String>
    },
    Progress{
        id:String,
        bytes:u64,
        verifying:bool
    },
    Finished{
        id:String,
        result:std::result::Result<Summary,
        String>
    },
    Prepared{
        files:Vec<(PathBuf,String,wire::SourceStamp)>,
        errors:usize
    }
}
pub struct Engine {
    session:String,
    fp:String,
    supported:bool,
    tasks:Vec<Task>,
    outbox:VecDeque<Message>,
    journal:PathBuf,
    worker_tx:mpsc::Sender<WorkerEvent>,
    pending_sources:usize
}
impl Drop for Engine {
    fn drop(&mut self){
        for task in &mut self.tasks {
            task.cancel.cancel();
            if let Some(part)=task.sink.take(){
                tokio::task::spawn_blocking(move||drop(part));
            }
        }
    }
}
impl Engine {
    pub fn new(session:String,fp:String,supported:bool,journal:PathBuf)->(Self,mpsc::Receiver<WorkerEvent>){
        let(tx,rx)=mpsc::channel(32);
        (Self{
            session,fp,supported,tasks:Vec::new(),outbox:VecDeque::new(),journal,worker_tx:tx,pending_sources:0
        },rx)
    }
    pub fn snapshot(&self)->Snapshot{
        Snapshot{
            session:Some(self.session.clone()),
            supported:self.supported,
            tasks:self.tasks.iter().map(|t|t.view.clone()).collect()
        }
    }
    pub fn drain(&mut self)->Vec<Message>{
        self.outbox.drain(..).collect()
    }
    fn count(&self,direction:&str)->usize{
        self.tasks.iter().filter(|t|t.view.direction==direction&&!terminal(&t.view.state)).count()
    }
    fn trim(&mut self){
        while self.tasks.iter().filter(|t|terminal(&t.view.state)).count()>40{
            if let Some(i)=self.tasks.iter().position(|t|terminal(&t.view.state)&&!t.worker_running){
                self.tasks.remove(i);
            } else{
                break;
            }
        }
    }
    fn add(&mut self,id:String,name:String,size:Option<u64>,direction:&str,source:Option<PathBuf>){
        let path=source.as_ref().map(|p|p.to_string_lossy().into_owned());
        self.tasks.push(Task{
            sink:None,worker_running:false,view:TaskView{
                id,name,size,direction:direction.into(),state:if direction=="send"{
                    "queued"
                } else{
                    "offered"
                }.into(),bytes:0,detail:if direction=="send"{
                    "等待发送"
                } else{
                    "请确认接收并选择保存位置"
                }.into(),path
            },source,source_stamp:None,target:None,accepted:false,ticket:None,cancel:Cancellation::new(),at:Instant::now(),digest:None,remote:None
        });
        self.trim();
    }
    pub fn command(&mut self,command:FileCommand)->Result<()> {
        ensure!(self.supported,"unsupported");
        match command {
            FileCommand::Queue(paths)=>{
                let available=16usize.saturating_sub(self.count("send")+self.pending_sources);
                ensure!(paths.len() <= available, "发送队列仅剩 {available} 个名额，整批尚未入队");
                if paths.is_empty(){
                    return Ok(());
                }
                self.pending_sources+=paths.len();
                let tx=self.worker_tx.clone();
                tokio::task::spawn_blocking(move||{
                    let mut files=Vec::new();
                    let mut errors=0;
                    for path in paths {
                        let value=(||->Result<_>{
                            ensure!(path.is_absolute(),"source_unavailable");
                            let name=path.file_name().and_then(|s|s.to_str()).context("source_unavailable")?.to_owned();
                            ensure!(!name.is_empty()&&name.len()<=240&&!name.chars().any(char::is_control),"source_unavailable");
                            let stamp = wire::SourceStamp::observe(&path)?;
                            Ok((path,name,stamp))
                        })();
                        match value{
                            Ok(f)=>files.push(f),Err(_)=>errors+=1
                        }
                    }
                    let _=tx.blocking_send(WorkerEvent::Prepared{
                        files,errors
                    });
                });
            }
            FileCommand::Retry{
                id
            }
            =>{
                let task=self.tasks.iter().find(|t|t.view.id==id).context("unknown task")?;
                ensure!(task.view.direction=="send"&&matches!(task.view.state.as_str(),"failed"|"unconfirmed"),"invalid retry");
                let path=task.source.clone().context("source_unavailable")?;
                return self.command(FileCommand::Queue(vec![path]));
            }
            FileCommand::Accept{
                id,
                target
            }
            =>{
                let task=self.tasks.iter_mut().find(|t|t.view.id==id).context("unknown task")?;
                ensure!(task.view.direction=="receive"&&task.view.state=="offered"&&!task.accepted,"invalid accept");
                ensure!(target.is_absolute()&&target.file_name().is_some(),"destination_unavailable");
                task.target=Some(target);
                task.accepted=true;
                task.state("waiting","已同意，等待传输通道");
                self.outbox.push_back(Message::FileDecision{
                    session:self.session.clone(),id,accept:true
                });
            }
            FileCommand::Reject{
                id
            }
            =>{
                let task=self.tasks.iter_mut().find(|t|t.view.id==id).context("unknown task")?;
                ensure!(task.view.direction=="receive"&&task.view.state=="offered"&&!task.accepted,"invalid reject");
                task.state("rejected","已拒绝接收");
                self.outbox.push_back(Message::FileDecision{
                    session:self.session.clone(),id,accept:false
                });
            }
            FileCommand::Cancel{
                id
            }
            =>{
                let task=self.tasks.iter_mut().find(|t|t.view.id==id).context("unknown task")?;
                if !terminal(&task.view.state)&&task.cancel.cancel(){
                    task.state("cancelled","已取消");
                    self.outbox.push_back(Message::FileCancel{
                        session:self.session.clone(),id,reason:"cancelled".into()
                    });
                }
            }
        }
        self.schedule();
        self.trim();
        Ok(())
    }
    pub fn control(&mut self,message:Message)->Result<()> {
        ensure!(self.supported,"unsupported");
        wire::check_message(&message)?;
        if let Message::FileOffer{
            session,
            id,
            sender,
            name,
            size
        }
        =message {
            ensure!(session==self.session&&sender==Origin::Android,"invalid offer sender/session");
            ensure!(!self.tasks.iter().any(|t|t.view.id==id),"duplicate offer");
            if self.count("receive")>=16{
                self.outbox.push_back(Message::FileCancel{
                    session,id,reason:"busy".into()
                });
            } else{
                self.add(id,name,size,"receive",None);
            }
            return Ok(());
        }
        let(session,id)=match &message{
            Message::FileDecision{
                session,
                id,
                ..
            }
            |Message::FileCancel{
                session,
                id,
                ..
            }
            |Message::FileResult{
                session,
                id,
                ..
            }
            =>(session,id),
            _=>bail!("unexpected file control")
        };
        ensure!(session==&self.session,"stale file session");
        let task=self.tasks.iter_mut().find(|t|&t.view.id==id).context("unsolicited file control")?;
        if terminal(&task.view.state){
            return Ok(());
        }
        match message {
            Message::FileDecision{
                accept,
                ..
            }
            =>{
                ensure!(task.view.direction=="send"&&task.view.state=="offered"&&!task.accepted,"unsolicited decision");
                if accept{
                    task.accepted=true;
                    task.state("waiting","手机已同意，准备传输");
                } else{
                    task.state("rejected","手机已拒绝接收");
                }
            }
            Message::FileCancel{
                reason,
                ..
            }
            =>{
                if task.cancel.cancel(){
                    task.state(if reason=="cancelled"{
                        "cancelled"
                    } else{
                        "failed"
                    },&reason);
                }
            }
            Message::FileResult{
                ok,
                bytes,
                sha256,
                reason,
                ..
            }
            =>{
                let expected_state = matches!(task.view.state.as_str(), "transferring" | "verifying" | "waiting")
                    || (!ok && task.view.state == "connecting");
                ensure!(task.view.direction == "send" && task.accepted && expected_state, "unsolicited result");
                task.remote=Some((ok,bytes,sha256,reason));
                Self::finish_sender(task)?;
            }
            _=>unreachable!(),
        }
        self.schedule();
        self.trim();
        Ok(())
    }
    fn finish_sender(task:&mut Task)->Result<()> {
        if let Some((ok,bytes,sha256,reason))=&task.remote {
            if !*ok {
                task.cancel.cancel();
                let reason=reason.clone().unwrap_or_else(||"io_error".into());
                task.state("failed",&reason);
            } else if let Some(local)=&task.digest {
                let matches=*bytes==task.view.bytes&&sha256.as_ref()==Some(local);
                task.state(if matches{
                    "completed"
                } else{
                    "failed"
                },if matches{
                    "手机已保存，校验完成"
                } else{
                    "hash_mismatch"
                });
            }
        }
        Ok(())
    }
    fn schedule(&mut self){
        // A cancelled task keeps its direction's worker slot until its owned
        // temporary file has actually been cleaned. New work cannot pile up.
        for t in &mut self.tasks {
            if terminal(&t.view.state){
                if let Some(mut part)=t.sink.take(){
                    let tx=self.worker_tx.clone();
                    let id=t.view.id.clone();
                    t.worker_running=true;
                    tokio::task::spawn_blocking(move||{
                        let detail=match part.cleanup(){
                            Ok(())=>"cancelled".into(),Err(e)=>format!("io_error: {e:#}")
                        };
                        let _=tx.blocking_send(WorkerEvent::Finished{
                            id,result:Err(detail)
                        });
                    });
                }
            }
        }
        for direction in ["send","receive"] {
            let busy=self.tasks.iter().any(|t|t.view.direction==direction&&matches!(t.view.state.as_str(),"offered"|"connecting"|"transferring"|"verifying"|"waiting")&&(direction=="send"||t.accepted));
            if direction=="send"&&!busy {
                if let Some(t)=self.tasks.iter_mut().find(|t|t.view.direction==direction&&t.view.state=="queued"){
                    t.state("offered","等待手机确认接收");
                    self.outbox.push_back(Message::FileOffer{
                        session:self.session.clone(),id:t.view.id.clone(),sender:Origin::Pc,name:t.view.name.clone(),size:t.view.size
                    });
                }
            }
            let active=self.tasks.iter().any(|t|t.view.direction==direction&&(t.worker_running||matches!(t.view.state.as_str(),"connecting"|"transferring"|"verifying")));
            if !active {
                if let Some(t)=self.tasks.iter_mut().find(|t|t.view.direction==direction&&t.accepted&&t.view.state=="waiting"&&t.digest.is_none()&&t.ticket.is_none()){
                    if direction=="receive"&&t.sink.is_none(){
                        t.worker_running=true;
                        t.state("waiting","正在准备保存位置");
                        let target=t.target.clone().unwrap();
                        let journal=self.journal.clone();
                        let id=t.view.id.clone();
                        let size=t.view.size;
                        let cancel=t.cancel.clone();
                        let tx=self.worker_tx.clone();
                        tokio::task::spawn_blocking(move||{
                            let result=(||->Result<storage::Part>{
                                ensure!(!cancel.cancelled(),"cancelled");
                                storage::Part::create(&target,&journal,size)
                            })().map_err(|e|format!("destination_unavailable: {e:#}"));
                            let _=tx.blocking_send(WorkerEvent::SinkPrepared{
                                id,result
                            });
                        });
                        continue;
                    }
                    let ticket=random_id(32);
                    t.ticket=Some((ticket.clone(),Instant::now()));
                    t.state("connecting","等待安全数据连接");
                    self.outbox.push_back(Message::FileReady{
                        session:self.session.clone(),id:t.view.id.clone(),ticket
                    });
                }
            }
        }
    }
    fn claim(&mut self,fp:&str,session:&str,id:&str,ticket:&str)->Result<usize>{
        // The actor consumes the ticket before handing any source/sink to a
        // worker. Failed or replayed data connections never touch file content.
        ensure!(self.supported&&fp==self.fp&&session==self.session,"invalid file session/pin");
        let index=self.tasks.iter().position(|t|t.view.id==id).context("unknown transfer")?;
        let task=&mut self.tasks[index];
        ensure!(task.accepted&&task.view.state=="connecting"&&!task.cancel.cancelled(),"consent required");
        let(saved,at)=task.ticket.as_ref().context("ticket consumed")?;
        ensure!(saved==ticket&&at.elapsed()<TICKET_TIMEOUT,"invalid ticket");
        task.ticket=None;
        task.worker_running=true;
        task.state("transferring","正在传输");
        Ok(index)
    }
    pub fn open<S>(&mut self,fp:&str,open:Message,mut stream:S)->Result<()> where S:tokio::io::AsyncRead+tokio::io::AsyncWrite+Unpin+Send+'static {
        let Message::FileOpen{
            session,
            id,
            ticket,
            ..
        }
        =open else{
            bail!("file_open required")
        };
        let index=self.claim(fp,&session,&id,&ticket)?;
        let task=&mut self.tasks[index];
        let mut sink=task.sink.take();
        let(source,size,cancel,tx)=(task.source.clone(),task.view.size,task.cancel.clone(),self.worker_tx.clone());
        let source_stamp = task.source_stamp.clone();
        let runtime=tokio::runtime::Handle::current();
        // Disk calls and hashing stay on the blocking pool. The runtime only
        // drives bounded socket I/O, leaving control frames and heartbeats free.
        tokio::task::spawn_blocking(move||{
            let result=runtime.block_on(async{
                write_data_ready(&mut stream, &id, &cancel, &mut sink).await?;
                if let Some(source)=source {
                    wire::send(&mut stream,&source,&id,&source_stamp.context("source_unavailable")?,&cancel,&tx).await
                } else {
                    wire::receive_part(&mut stream,sink.context("destination_unavailable")?,&id,size,&cancel,&tx).await
                }
            });
            let result=result.map_err(|e|format!("{e:#}"));
            let _=tx.blocking_send(WorkerEvent::Finished{
                id,result
            });
        });
        Ok(())
    }
    pub fn worker(&mut self,event:WorkerEvent)->Option<String>{
        if let WorkerEvent::SinkPrepared{
            id,
            result
        }
        =event {
            let Some(t)=self.tasks.iter_mut().find(|t|t.view.id==id)else{
                if let Ok(part)=result{
                    tokio::task::spawn_blocking(move||drop(part));
                }
                return None;
            };
            t.worker_running=false;
            match result {
                Ok(part)=>{
                    t.sink=Some(part);
                }
                Err(error)=>{
                    if !terminal(&t.view.state){
                        t.state(if t.cancel.cancelled(){
                            "cancelled"
                        } else{
                            "failed"
                        },&error);
                        self.outbox.push_back(Message::FileResult{
                            session:self.session.clone(),id:t.view.id.clone(),ok:false,bytes:0,sha256:None,reason:Some(if t.cancel.cancelled(){
                                "cancelled"
                            } else{
                                "destination_unavailable"
                            }.into())
                        });
                    }
                }
            }
            self.schedule();
            self.trim();
            return None;
        }
        if let WorkerEvent::Prepared{
            files,
            errors
        }
        =event {
            self.pending_sources=self.pending_sources.saturating_sub(files.len()+errors);
            if errors > 0 {
                self.schedule();
                return Some(format!("{errors} 个源文件无法读取或超出限制，整批尚未入队"));
            }
            for(path,name,stamp)in files{
                self.add(random_id(16),name,Some(stamp.len),"send",Some(path));
                if let Some(task) = self.tasks.last_mut() {
                    task.source_stamp = Some(stamp);
                }
            }
            self.schedule();
            return None;
        }
        let id=match &event{
            WorkerEvent::Progress{
                id,
                ..
            }
            |WorkerEvent::Finished{
                id,
                ..
            }
            =>id,
            _=>unreachable!()
        };
        let Some(t)=self.tasks.iter_mut().find(|t|&t.view.id==id)else{
            return None
        };
        if matches!(&event,WorkerEvent::Finished{
            ..
        }){
            t.worker_running=false;
        }
        if terminal(&t.view.state){
            if let WorkerEvent::Finished{
                result:Err(error),
                ..
            }
            =&event{
                if error.contains("temporary file remains")||error.contains("清理"){
                    t.view.detail=format!("{}；{error}",t.view.detail);
                }
            }
            self.schedule();
            self.trim();
            return None;
        }
        match event {
            WorkerEvent::Progress{
                bytes,
                verifying,
                ..
            }
            =>{
                t.view.bytes=bytes;
                if verifying{
                    t.state("verifying","正在校验并保存");
                }
            }
            WorkerEvent::Finished{
                result,
                ..
            }
            =>match result{
                Ok(summary)=>{
                    t.view.bytes=summary.bytes;
                    t.digest=Some(summary.sha256.clone());
                    if t.view.direction=="receive"{
                        t.view.path=summary.path.map(|p|p.to_string_lossy().into_owned());
                        t.state("completed","已保存，校验完成");
                        self.outbox.push_back(Message::FileResult{
                            session:self.session.clone(),id:t.view.id.clone(),ok:true,bytes:summary.bytes,sha256:Some(summary.sha256),reason:None
                        });
                    } else{
                        t.state("waiting","已发送，等待手机保存确认");
                        let _=Self::finish_sender(t);
                    }
                }
                Err(error)=>{
                    let code=error_code(&error);
                    t.state(if code=="cancelled"{
                        "cancelled"
                    } else{
                        "failed"
                    },&error);
                    self.outbox.push_back(if t.view.direction=="receive"{
                        Message::FileResult{
                            session:self.session.clone(),id:t.view.id.clone(),ok:false,bytes:t.view.bytes,sha256:None,reason:Some(code.into())
                        }
                    } else{
                        Message::FileCancel{
                            session:self.session.clone(),id:t.view.id.clone(),reason:code.into()
                        }
                    });
                }
            },
            _=>unreachable!()
        }
        self.schedule();
        self.trim();
        None
    }
    pub fn tick(&mut self){
        for t in &mut self.tasks{
            if terminal(&t.view.state){
                continue;
            }
            let expired=match t.view.state.as_str(){
                "offered"=>t.at.elapsed()>=CONSENT_TIMEOUT,
                "connecting"=>t.ticket.as_ref().is_some_and(|(_,at)|at.elapsed()>=TICKET_TIMEOUT),
                "waiting" if t.digest.is_some()=>t.at.elapsed()>=RESULT_TIMEOUT,
                _=>false
            };
            if expired&&t.cancel.cancel(){
                let unconfirmed=t.view.direction=="send"&&t.digest.is_some();
                t.state(if unconfirmed{
                    "unconfirmed"
                } else{
                    "failed"
                },if unconfirmed{
                    "未确认手机是否已保存"
                } else{
                    "timeout"
                });
                self.outbox.push_back(Message::FileCancel{
                    session:self.session.clone(),id:t.view.id.clone(),reason:"timeout".into()
                });
            }
        }
        self.schedule();
        self.trim();
    }
    pub fn disconnect(&mut self)->Snapshot{
        for t in &mut self.tasks{
            if !terminal(&t.view.state){
                if t.cancel.cancel(){
                    t.state("failed","disconnected");
                } else{
                    let saved=t.cancel.saved.lock().unwrap().clone();
                    if let Some(saved)=saved{
                        t.view.bytes=saved.bytes;
                        t.view.path=saved.path.map(|p|p.to_string_lossy().into_owned());
                        t.state("completed","已保存，校验完成");
                    }
                }
            }
        }
        let mut s=self.snapshot();
        s.session=None;
        s.supported=false;
        s
    }
}
fn error_code(error:&str)->&str{
    for code in ["cancelled","timeout","source_unavailable","destination_unavailable","size_mismatch","hash_mismatch","too_large","disconnected"]{
        if error.starts_with(code){
            return code;
        }
    }
    "io_error"
}
#[derive(Clone,Default)] pub struct ProbeFiles {
    pub source:Option<PathBuf>,
    pub receive:Option<PathBuf>
}
impl ProbeFiles {
    pub fn from_args(opts:&crate::Options)->Result<Self>{
        let mut result=Self::default();
        let mut args=std::env::args_os().skip(1);
        while let Some(arg)=args.next(){
            match arg.to_str(){
                Some("--probe-file-source")=>result.source=Some(PathBuf::from(args.next().context("missing synthetic source")?)),
                Some("--probe-file-receive")=>result.receive=Some(PathBuf::from(args.next().context("missing synthetic receive directory")?)),
                _=>()
            }
        }
        if result.source.is_none()&&result.receive.is_none(){
            return Ok(result);
        }
        ensure!(opts.probe&&opts.bind.is_loopback(),"synthetic files require loopback probe");
        let root=opts.state.join("file-test").canonicalize().context("create probe state's file-test directory first")?;
        if let Some(source)=&mut result.source{
            *source=source.canonicalize()?;
            ensure!(source.starts_with(&root)&&source.is_file(),"synthetic source outside file-test");
        }
        if let Some(receive)=&mut result.receive{
            *receive=receive.canonicalize()?;
            ensure!(receive.starts_with(&root)&&receive.is_dir(),"synthetic target outside file-test");
        }
        Ok(result)
    }
}
impl Engine {
    pub fn has_pending(&self)->bool{
        self.pending_sources>0||self.tasks.iter().any(|t|!terminal(&t.view.state))
    }
    pub fn notice(&mut self,detail:String){
        self.add(random_id(16),"文件操作".into(),None,"send",None);
        let task=self.tasks.last_mut().unwrap();
        task.state("failed",&detail);
        self.trim();
    }
    pub fn probe_accept(&mut self,directory:&std::path::Path){
        let targets:Vec<_>=self.tasks.iter().filter(|t|t.view.direction=="receive"&&t.view.state=="offered").map(|t|(t.view.id.clone(),directory.join(storage::safe_name(&t.view.name)))).collect();
        for(id,target)in targets{
            if let Err(e)=self.command(FileCommand::Accept{
                id,target
            }){
                self.notice(e.to_string());
            }
        }
    }
}
impl Engine {
    pub fn disconnected_finalizer(&self,mut snapshot:Snapshot)->impl FnOnce()->Snapshot+Send+'static {
        let tokens:Vec<_>=self.tasks.iter().map(|t|(t.view.id.clone(),t.cancel.clone())).collect();
        move||{
            for view in &mut snapshot.tasks{
                if terminal(&view.state){
                    continue;
                }
                if let Some((_,cancel))=tokens.iter().find(|(id,_)|id==&view.id){
                    let _commit=cancel.lock.lock().unwrap();
                    let saved=cancel.saved.lock().unwrap().clone();
                    if let Some(saved)=saved{
                        view.bytes=saved.bytes;
                        view.path=saved.path.map(|p|p.to_string_lossy().into_owned());
                        view.state="completed".into();
                        view.detail="已保存，校验完成".into();
                    } else{
                        view.state="failed".into();
                        view.detail="disconnected".into();
                    }
                }
            }
            snapshot
        }
    }
}

#[cfg(test)]
mod finalization_tests {
    use super::*;
    #[test]
    fn early_remote_success_waits_for_local_digest_and_late_progress_is_inert() {
        let (mut e,_)=Engine::new("A".repeat(32),"pin".into(),true,PathBuf::new());
        let id=random_id(16);let hash="a".repeat(64);
        e.add(id.clone(),"synthetic".into(),Some(4),"send",Some(PathBuf::from("synthetic")));e.schedule();
        e.control(Message::FileDecision{session:e.session.clone(),id:id.clone(),accept:true}).unwrap();
        let ticket=e.tasks[0].ticket.as_ref().unwrap().0.clone();e.claim("pin",&e.session.clone(),&id,&ticket).unwrap();
        e.control(Message::FileResult{session:e.session.clone(),id:id.clone(),ok:true,bytes:4,sha256:Some(hash.clone()),reason:None}).unwrap();
        assert_ne!(e.tasks[0].view.state,"completed");
        e.worker(WorkerEvent::Finished{id:id.clone(),result:Ok(Summary{bytes:4,sha256:hash,path:None})});
        assert_eq!(e.tasks[0].view.state,"completed");
        e.worker(WorkerEvent::Progress{id:id.clone(),bytes:1,verifying:false});
        e.control(Message::FileCancel{session:e.session.clone(),id,reason:"cancelled".into()}).unwrap();
        assert_eq!(e.tasks[0].view.state,"completed");assert_eq!(e.tasks[0].view.bytes,4);
    }
    #[tokio::test]
    async fn destination_preflight_failure_never_issues_a_ticket() {
        let base=PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("target/test-state").join(format!("preflight-{}",random_id(8)));
        std::fs::create_dir_all(&base).unwrap();
        let (mut e,mut rx)=Engine::new("A".repeat(32),"pin".into(),true,base.join("journal"));let id=random_id(16);
        e.control(Message::FileOffer{session:e.session.clone(),id:id.clone(),sender:Origin::Android,name:"test".into(),size:Some(1)}).unwrap();
        e.command(FileCommand::Accept{id,target:base.join("missing-parent/target.txt")}).unwrap();
        assert!(!e.drain().iter().any(|m|matches!(m,Message::FileReady{..})));
        e.worker(rx.recv().await.unwrap());assert_eq!(e.tasks[0].view.state,"failed");
        let output=e.drain();assert!(!output.iter().any(|m|matches!(m,Message::FileReady{..})));assert!(output.iter().any(|m|matches!(m,Message::FileResult{ok:false,..})));
        drop(e);std::fs::remove_dir_all(base).unwrap();
    }
}

#[cfg(test)]
mod review_round1_tests {
    use super::*;

    #[test]
    fn review_round1_r1_failed_receipt_before_data_open_is_task_local() {
        let (mut engine,_)=Engine::new("A".repeat(32),"synthetic-pin".into(),true,PathBuf::new());
        let first=random_id(16);let second=random_id(16);
        for id in [&first,&second] {
            engine.add(id.clone(),"synthetic.bin".into(),Some(1),"send",Some(PathBuf::from("synthetic-only")));
        }
        engine.schedule();
        engine.control(Message::FileDecision{session:engine.session.clone(),id:first.clone(),accept:true}).unwrap();
        assert_eq!(engine.tasks[0].view.state,"connecting");
        let old_ticket=engine.tasks[0].ticket.as_ref().unwrap().0.clone();
        let result=engine.control(Message::FileResult{session:engine.session.clone(),id:first.clone(),ok:false,bytes:0,sha256:None,reason:Some("destination_unavailable".into())});
        assert!(result.is_ok(),"accepted receiver failure must not escape and close the control actor: {result:?}");
        assert_eq!(engine.tasks[0].view.state,"failed");assert!(engine.tasks[0].ticket.is_none());
        assert!(engine.claim("synthetic-pin",&engine.session.clone(),&first,&old_ticket).is_err());
        assert_eq!(engine.session,"A".repeat(32));assert_eq!(engine.tasks[1].view.state,"offered");
        engine.control(Message::FileDecision{session:engine.session.clone(),id:second,accept:true}).unwrap();
        assert_eq!(engine.tasks[1].view.state,"connecting");
    }

    struct FailingSink { cleaned:Arc<std::sync::atomic::AtomicBool> }
    impl StagedCleanup for FailingSink {
        fn cleanup_staged(&mut self)->Result<()> {
            self.cleaned.store(true,Ordering::SeqCst);
            bail!("io_error: temporary file remains at synthetic/.lumilink-owned.part")
        }
    }
    #[tokio::test]
    async fn review_round1_r2_ready_write_failure_preserves_staged_cleanup_error() {
        let cleaned=Arc::new(std::sync::atomic::AtomicBool::new(false));
        let mut sink=Some(FailingSink{cleaned:cleaned.clone()});
        let (mut writer,peer)=tokio::io::duplex(32);drop(peer);
        let error=write_data_ready(&mut writer,&random_id(16),&Cancellation::new(),&mut sink).await.unwrap_err();
        assert!(cleaned.load(Ordering::SeqCst),"a pre-stream write failure must explicitly clean the staged sink");
        let detail=format!("{error:#}");
        assert!(detail.contains("temporary file remains at synthetic/.lumilink-owned.part"),"{detail}");
        assert!(detail.contains("transfer:"),"original socket failure must remain visible: {detail}");
    }
}
