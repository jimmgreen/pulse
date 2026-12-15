#include "content_sort_sql.h"
#include "content_result_store.h"
#include "../common/current_user_security.h"
#include "../../third_party/sqlite/sqlite3.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <objbase.h>

namespace pulse::index {
namespace {
struct Statement {
    sqlite3_stmt* p = nullptr;
    Statement(sqlite3* db, const char* sql) { sqlite3_prepare_v2(db, sql, -1, &p, nullptr); }
    ~Statement() { sqlite3_finalize(p); }
    bool Step() { return p && sqlite3_step(p) == SQLITE_DONE; }
    void Reset() { sqlite3_reset(p); sqlite3_clear_bindings(p); }
    void Int(int i, uint64_t n) { sqlite3_bind_int64(p, i, static_cast<sqlite3_int64>(n)); }
    void Text(int i, const std::wstring& s) { sqlite3_bind_text16(p, i, s.data(), static_cast<int>(s.size()*2), SQLITE_TRANSIENT); }
};
std::wstring Column(sqlite3_stmt* p, int i) {
    const auto* text = static_cast<const wchar_t*>(sqlite3_column_text16(p,i));
    return text ? std::wstring(text, sqlite3_column_bytes16(p,i)/2) : std::wstring{};
}
fs::DirEntry ReadEntry(sqlite3_stmt* p) {
    fs::DirEntry entry;
    entry.name = Column(p,0); entry.full_path = Column(p,1);
    entry.size = static_cast<uint64_t>(sqlite3_column_int64(p,2));
    const auto stamp = static_cast<uint64_t>(sqlite3_column_int64(p,3));
    entry.mtime = {static_cast<DWORD>(stamp), static_cast<DWORD>(stamp >> 32)};
    entry.attrs = FILE_ATTRIBUTE_NORMAL;
    return entry;
}
ContentResultStore::Row ReadRow(sqlite3_stmt* p) {
    ContentResultStore::Row row;
    row.entry = ReadEntry(p);
    row.snippet = Column(p,5);
    row.file_id = static_cast<uint64_t>(sqlite3_column_int64(p,6));
    const auto line = sqlite3_column_int(p,4);
    if (line) row.snippet = L"L" + std::to_wstring(line) + L"  " + row.snippet;
    return row;
}
std::string SortOrder(ContentResultSort sort, bool descending, bool stable_ties = false) {
    std::string order = stable_ties ? "seq" : "file_id";
    if (sort == ContentResultSort::Name) order = "name COLLATE PULSE_ORDINAL";
    else if (sort == ContentResultSort::Type) order = "pulse_extension(path) COLLATE PULSE_ORDINAL";
    else if (sort == ContentResultSort::Path) order = "path COLLATE PULSE_ORDINAL";
    else if (sort == ContentResultSort::Size) order = "size";
    else if (sort == ContentResultSort::Mtime) order = "mtime";
    order += descending ? " DESC" : " ASC";
    return order + (stable_ties ? ",seq ASC" : ",file_id ASC,seq ASC");
}
}
struct ContentResultStore::Impl {
    HWND notify; UINT message;
    sqlite3* db = nullptr;
    std::wstring path;
    std::mutex io, mu;
    std::condition_variable wake;
    uint64_t trim_at = 0; // Protected by mu. Zero after the one-shot idle trim.
    std::deque<std::function<void()>> tasks;
    std::map<size_t,std::vector<Row>> pages;
    std::deque<size_t> lru;
    size_t displayed = SIZE_MAX, previous_displayed = SIZE_MAX;
    std::set<size_t> pending;
    std::atomic<size_t> count{0}, raw{0};
    // Only the bounded semantic shortlist uses this side table. Keep ordinary
    // searches on the existing spool schema and streaming membership path.
    std::set<std::wstring> related;
    std::atomic<size_t> related_count{0};
    std::atomic<bool> expanded{false};
    std::atomic<uint64_t> revision{0}, filter_epoch{0}, page_epoch{0};
    std::atomic<DWORD> error{0};
    std::atomic<bool> stopping{false}, filtering{false};
    Filter filter;
    std::string order = "seq";
    std::string requested_order;
    std::string indexed_order;
    std::atomic<uint64_t> sort_epoch{0};
    std::atomic<bool> sorting{false};
    std::atomic<bool> stream_order{false};
    bool dynamic_visible = false;
    Impl(HWND n, UINT m):notify(n),message(m) {}
    ~Impl() {
        if (db) sqlite3_close(db);
        if (!path.empty()) DeleteFileW(path.c_str());
    }
    void Notify() { ++revision; if(notify && message) PostMessageW(notify,message,0,0); }
    void FinishSort(uint64_t epoch) {
        std::lock_guard lock(mu);
        if (epoch==sort_epoch) sorting=false;
    }
    bool Exec(const char* sql) { return sqlite3_exec(db,sql,nullptr,nullptr,nullptr)==SQLITE_OK; }
    bool EnsureOrderIndex(const std::string& next_order) {
        if (next_order.empty() || indexed_order==next_order) return true;
        indexed_order.clear();
        if (!Exec("DROP INDEX IF EXISTS hits_display_order") ||
            !Exec(("CREATE INDEX hits_display_order ON hits("+next_order+")").c_str())) return false;
        indexed_order=next_order;
        return true;
    }
    std::string RowsQuery(ResolveMode mode = ResolveMode::FullRows) const {
        // Keep ReadRow's column positions while skipping the body for file commands.
        std::string sql = mode == ResolveMode::FileActions
            ? "SELECT h.name,h.path,h.size,h.mtime,0,NULL,h.file_id "
            : "SELECT h.name,h.path,h.size,h.mtime,h.line,h.snippet,h.file_id ";
        if (!dynamic_visible) return sql + "FROM visible v JOIN hits h ON h.seq=v.seq WHERE v.pos>=?1 AND v.pos<?2 ORDER BY v.pos";
        return sql + "FROM hits AS h INDEXED BY hits_display_order "
            "WHERE seq IN (SELECT seq FROM visible_members) ORDER BY " + order +
            " LIMIT (?2-?1) OFFSET ?1";
    }
    // Positions are derived on demand; streaming writes only changed membership.
    // Each representation switch commits before changing its in-memory mode.
    bool UseDynamicVisible(const std::string& next_order) {
        if (dynamic_visible && order == next_order) return true;
        if (!Exec("BEGIN")) return false;
        bool ok = dynamic_visible ? Exec("DROP VIEW visible") :
            Exec("CREATE TABLE visible_members(seq INTEGER PRIMARY KEY REFERENCES hits(seq) ON DELETE CASCADE);"
                 "INSERT INTO visible_members SELECT seq FROM visible; DROP TABLE visible;");
        ok = ok && Exec(("CREATE VIEW visible AS SELECT row_number() OVER (ORDER BY " + next_order +
            ")-1 AS pos,seq FROM hits INDEXED BY hits_display_order "
            "WHERE seq IN (SELECT seq FROM visible_members)").c_str());
        if (!ok || !Exec("COMMIT")) { Exec("ROLLBACK"); return false; }
        dynamic_visible = true;
        order = next_order;
        return true;
    }
    bool MaterializeVisible() {
        if (!dynamic_visible) return true;
        if (!Exec("BEGIN")) return false;
        const bool ok = Exec("CREATE TABLE materialized_visible(pos INTEGER PRIMARY KEY,seq INTEGER);"
            "INSERT INTO materialized_visible SELECT pos,seq FROM visible; DROP VIEW visible;"
            "ALTER TABLE materialized_visible RENAME TO visible; DROP TABLE visible_members;");
        if (!ok || !Exec("COMMIT")) { Exec("ROLLBACK"); return false; }
        dynamic_visible = false;
        return true;
    }
    bool Open() {
        {
            std::lock_guard lock(mu);
            if (!trim_at) wake.notify_one();
            trim_at = GetTickCount64() + 30000;
        }
        if(db) return true;
        wchar_t directory[32768]{};
        if(!GetTempPathW(ARRAYSIZE(directory),directory)) return false;
        GUID id{}; if(FAILED(CoCreateGuid(&id))) return false;
        wchar_t token[40]{}; StringFromGUID2(id,token,40);
        path=std::wstring(directory)+L"Pulse-results-"+token+L".sqlite";
        CurrentUserSecurityAttributes security;
        HANDLE file=CreateFileW(path.c_str(),GENERIC_WRITE,0,security ? security.get() : nullptr,CREATE_NEW,FILE_ATTRIBUTE_TEMPORARY,nullptr);
        if(file==INVALID_HANDLE_VALUE) return false;
        CloseHandle(file);
        if(sqlite3_open16(path.c_str(),&db)!=SQLITE_OK) return false;
        sqlite3_create_collation(db,"PULSE_ORDINAL",SQLITE_UTF16,nullptr,OrdinalCollation);
        sqlite3_create_function_v2(db,"pulse_extension",1,SQLITE_UTF16|SQLITE_DETERMINISTIC,nullptr,SqlExtension,nullptr,nullptr,nullptr);
        return Exec("PRAGMA foreign_keys=ON; PRAGMA journal_mode=MEMORY; PRAGMA synchronous=OFF; PRAGMA cache_size=-2048; PRAGMA temp_store=FILE; CREATE TABLE hits(seq INTEGER PRIMARY KEY,name TEXT,path TEXT,size INTEGER,mtime INTEGER,line INTEGER,snippet TEXT,file_id INTEGER NOT NULL DEFAULT 0); CREATE UNIQUE INDEX hits_identity ON hits(file_id) WHERE file_id<>0; CREATE TABLE visible(pos INTEGER PRIMARY KEY,seq INTEGER);");
    }
    void Enqueue(std::function<void()> task) {
        { std::lock_guard lock(mu); if(stopping) return; tasks.push_back(std::move(task)); }
        wake.notify_one();
    }
    void Run() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock lock(mu);
                if (!stopping && tasks.empty()) {
                    const auto now = GetTickCount64();
                    if (!trim_at) { wake.wait(lock); continue; }
                    if (now < trim_at) { wake.wait_for(lock, std::chrono::milliseconds(trim_at - now)); continue; }
                    // A viewport can straddle a page boundary. Speculative loads
                    // must not displace the last two pages actually read.
                    lock.unlock();
                    decltype(pages) retired;
                    std::lock_guard database(io);
                    lock.lock();
                    if (stopping || !tasks.empty() || GetTickCount64() < trim_at) continue;
                    trim_at = 0;
                    std::erase_if(lru, [&](size_t page) {
                        if (page == displayed || page == previous_displayed) return false;
                        retired.insert(pages.extract(page));
                        return true;
                    });
                    lock.unlock();
                    // Retire strings off the paint lock and keep the disk spool.
                    if (db) sqlite3_db_release_memory(db);
                    continue;
                }
                if(stopping) { tasks.clear(); return; }
                task=std::move(tasks.front()); tasks.pop_front();
            }
            task();
        }
    }
    void Load(size_t page, uint64_t epoch) {
        std::vector<Row> rows;
        {
            std::lock_guard lock(io);
            if(!stopping && epoch==page_epoch && Open()) {
                Statement query(db,RowsQuery().c_str());
                if(query.p) {
                    query.Int(1,page*kPageSize); query.Int(2,(page+1)*kPageSize);
                    int rc=SQLITE_DONE;
                    while(!stopping && (rc=sqlite3_step(query.p))==SQLITE_ROW) rows.push_back(ReadRow(query.p));
                    if(rc!=SQLITE_DONE) error=ERROR_DATABASE_FAILURE;
                } else error=ERROR_DATABASE_FAILURE;
            }
        }
        {
            std::lock_guard lock(mu);
            if(epoch!=page_epoch || stopping) return;
            pending.erase(page);
            std::erase(lru,page);
            while(pages.size()>=kCachePages && !lru.empty()) { pages.erase(lru.front()); lru.pop_front(); }
            pages[page]=std::move(rows); lru.push_back(page);
        }
        Notify();
    }
    // Caller holds io. Read replacements before publishing so paints retain
    // complete old pages throughout an order or live-result update.
    void RefreshPages(size_t new_count) {
        std::map<size_t,std::vector<Row>> replacement;
        std::deque<size_t> recent;
        {
            std::lock_guard lock(mu);
            recent=lru;
        }
        for (size_t page : recent) {
            if (page*kPageSize>=new_count) continue;
            Statement read(db,RowsQuery().c_str());
            read.Int(1,page*kPageSize); read.Int(2,(page+1)*kPageSize);
            auto& rows=replacement[page];
            int rc=SQLITE_DONE;
            while (read.p && (rc=sqlite3_step(read.p))==SQLITE_ROW) rows.push_back(ReadRow(read.p));
            if (!read.p || rc!=SQLITE_DONE) error=ERROR_DATABASE_FAILURE;
        }
        std::lock_guard lock(mu);
        ++page_epoch; ++revision; pending.clear(); pages.swap(replacement); lru.clear();
        for (size_t page : recent) if (pages.contains(page)) lru.push_back(page);
        count=new_count;
    }
};
ContentResultStore::ContentResultStore(HWND notify,UINT message):impl_(std::make_shared<Impl>(notify,message)) {
    std::thread([state=impl_]{state->Run();}).detach();
}
ContentResultStore::~ContentResultStore() {
    { std::lock_guard lock(impl_->mu); impl_->stopping=true; }
    impl_->wake.notify_one();
}
bool ContentResultStore::Append(const std::vector<ContentHit>& hits) {
    if(hits.empty()) return true;
    auto& p=*impl_; std::lock_guard lock(p.io);
    std::string order;
    {
        std::lock_guard cache(p.mu);
        order=p.requested_order;
    }
    if(p.stopping || !p.Open() || !p.MaterializeVisible() || !p.EnsureOrderIndex(order) || !p.Exec("BEGIN")) { p.error=ERROR_DATABASE_FAILURE; p.Notify(); return false; }
    Statement insert(p.db,"INSERT INTO hits VALUES(?1,?2,?3,?4,?5,?6,?7,?8)");
    Statement visible(p.db,"INSERT INTO visible VALUES(?1,?2)");
    Statement sequence(p.db,"SELECT coalesce(max(seq),-1)+1 FROM hits");
    size_t raw=p.raw, count=p.count;
    bool ok=insert.p && visible.p && sequence.p && sqlite3_step(sequence.p)==SQLITE_ROW;
    uint64_t next_seq=ok ? static_cast<uint64_t>(sqlite3_column_int64(sequence.p,0)) : 0;
    sequence.Reset();
    for(const auto& hit:hits) {
        if(!ok || p.stopping) { ok=false; break; }
        insert.Int(1,next_seq); insert.Text(2,hit.name); insert.Text(3,hit.path);
        insert.Int(4,hit.size); insert.Int(5,hit.modified); insert.Int(6,hit.line); insert.Text(7,hit.snippet); insert.Int(8,hit.file_id);
        ok=insert.Step(); insert.Reset();
        fs::DirEntry entry; entry.name=hit.name; entry.full_path=hit.path; entry.size=hit.size; entry.attrs=FILE_ATTRIBUTE_NORMAL;
        entry.mtime={static_cast<DWORD>(hit.modified),static_cast<DWORD>(hit.modified >> 32)};
        if(ok && (!p.filter || p.filter(entry))) {
            visible.Int(1,count++); visible.Int(2,next_seq); ok=visible.Step(); visible.Reset();
        }
        ++raw; ++next_seq;
    }
    if (ok && !order.empty()) {
        // New hits have already passed the active filter. Merge their display
        // positions using the reusable disk index. Swapping one completed table
        // avoids sorting and writing every prior position twice per small batch.
        const std::string membership=p.filter ? " WHERE seq IN (SELECT seq FROM visible)" : "";
        ok=p.Exec("CREATE TABLE appended_order(pos INTEGER PRIMARY KEY,seq INTEGER)") &&
           p.Exec(("INSERT INTO appended_order SELECT row_number() OVER (ORDER BY "+order+
                   ")-1,seq FROM hits INDEXED BY hits_display_order"+membership).c_str()) &&
           p.Exec("DROP TABLE visible; ALTER TABLE appended_order RENAME TO visible;");
    }
    if(!ok || !p.Exec("COMMIT")) { p.Exec("ROLLBACK"); p.error=ERROR_DATABASE_FAILURE; p.Notify(); return false; }
    if (!order.empty()) p.order=std::move(order);
    p.raw=raw;
    p.RefreshPages(count);
    return true;
}
size_t ContentResultStore::Count() const { return impl_->count; }
bool ContentResultStore::ApplyChanges(const std::vector<ContentHit>& hits, ContentResultSort sort, bool descending) {
    return UpsertChanges(hits,sort,descending,false);
}
bool ContentResultStore::StreamUpsert(const std::vector<ContentHit>& hits, ContentResultSort sort, bool descending) {
    return UpsertChanges(hits,sort,descending,true);
}
bool ContentResultStore::UpsertChanges(const std::vector<ContentHit>& hits, ContentResultSort sort, bool descending, bool streaming) {
    if (hits.empty()) return true;
    auto& p = *impl_; std::lock_guard lock(p.io);
    if (streaming) p.stream_order=true;
    std::string order = SortOrder(sort,descending,p.stream_order);
    {
        std::lock_guard cache(p.mu);
        if (!p.requested_order.empty()) order=p.requested_order;
    }
    if (p.stopping || !p.Open() ||
        (streaming ? (!p.EnsureOrderIndex(order) || !p.UseDynamicVisible(order)) : !p.MaterializeVisible()) ||
        !p.Exec("BEGIN")) { p.error=ERROR_DATABASE_FAILURE; p.Notify(); return false; }
    bool ok = p.Exec("CREATE UNIQUE INDEX IF NOT EXISTS hits_path ON hits(path COLLATE PULSE_ORDINAL)");
    Statement remove(p.db, "DELETE FROM hits WHERE path=?1 COLLATE PULSE_ORDINAL AND (?2=0 OR file_id=?2)");
    // A temporary task result gaining its index identity is still the same
    // displayed row. Only a genuine overwrite/rename conflict removes it.
    Statement conflict(p.db, "DELETE FROM hits WHERE path=?1 COLLATE PULSE_ORDINAL AND file_id<>?2 AND (file_id<>0 OR EXISTS(SELECT 1 FROM hits WHERE file_id=?2))");
    Statement identity(p.db, "UPDATE hits SET path=?1 WHERE file_id=?2 AND ?2<>0");
    Statement put(p.db, "INSERT INTO hits(seq,name,path,size,mtime,line,snippet,file_id) VALUES((SELECT coalesce(max(seq),-1)+1 FROM hits),?1,?2,?3,?4,?5,?6,?7) ON CONFLICT(path) DO UPDATE SET name=excluded.name,size=excluded.size,mtime=excluded.mtime,line=excluded.line,snippet=excluded.snippet,file_id=CASE WHEN excluded.file_id=0 THEN hits.file_id ELSE excluded.file_id END");
    Statement present(p.db,"SELECT 1 FROM hits WHERE path=?1 COLLATE PULSE_ORDINAL");
    Statement admit(p.db,streaming ? "INSERT OR IGNORE INTO visible_members SELECT seq FROM hits WHERE path=?1 COLLATE PULSE_ORDINAL" : "SELECT 1");
    Statement exclude(p.db,streaming ? "DELETE FROM visible_members WHERE seq IN (SELECT seq FROM hits WHERE path=?1 COLLATE PULSE_ORDINAL)" : "SELECT 1");
    size_t stream_raw=p.raw, stream_count=p.count;
    auto related = p.related;
    // There are no application triggers here: the only indirect changes made
    // by a hits deletion are its ON DELETE CASCADE membership deletions.
    auto account_deleted = [&](sqlite3_int64 before) {
        if (!streaming) return;
        const auto deleted = sqlite3_changes64(p.db);
        stream_raw -= static_cast<size_t>(deleted);
        stream_count -= static_cast<size_t>(sqlite3_total_changes64(p.db) - before - deleted);
    };
    for (const auto& hit : hits) {
        if (!ok || p.stopping) { ok = false; break; }
        const bool suggestion = hit.group == kRelatedContentGroup && !hit.removed;
        if (streaming) {
            if (suggestion) related.insert(hit.path);
            else if (!related.empty()) related.erase(hit.path);
        }
        if (hit.removed) {
            remove.Text(1,hit.path); remove.Int(2,hit.file_id);
            const auto before = sqlite3_total_changes64(p.db);
            ok=remove.Step();
            if (ok) account_deleted(before);
            remove.Reset();
        }
        else {
            if (hit.file_id) {
                conflict.Text(1,hit.path); conflict.Int(2,hit.file_id);
                const auto before = sqlite3_total_changes64(p.db);
                ok=conflict.Step();
                if (ok) account_deleted(before);
                conflict.Reset();
                identity.Text(1,hit.path); identity.Int(2,hit.file_id); ok=ok && identity.Step(); identity.Reset();
                if (!ok) break;
            }
            bool inserted = false;
            if (streaming) {
                present.Text(1,hit.path);
                const int rc = present.p ? sqlite3_step(present.p) : SQLITE_ERROR;
                ok = rc == SQLITE_ROW || rc == SQLITE_DONE;
                inserted = rc == SQLITE_DONE;
                present.Reset();
                if (!ok) break;
            }
            put.Text(1,hit.name); put.Text(2,hit.path); put.Int(3,hit.size); put.Int(4,hit.modified);
            put.Int(5,hit.line); put.Text(6,hit.snippet); put.Int(7,hit.file_id); ok=put.Step(); put.Reset();
            if (ok && streaming) {
                if (inserted) ++stream_raw;
                fs::DirEntry entry; entry.name=hit.name; entry.full_path=hit.path; entry.size=hit.size; entry.attrs=FILE_ATTRIBUTE_NORMAL;
                entry.mtime={static_cast<DWORD>(hit.modified),static_cast<DWORD>(hit.modified>>32)};
                const bool admitted = (!suggestion || p.expanded) && (!p.filter || p.filter(entry));
                auto& changed = admitted ? admit : exclude;
                changed.Text(1,hit.path); ok=changed.Step();
                if (ok) {
                    const auto changes = static_cast<size_t>(sqlite3_changes64(p.db));
                    if (admitted) stream_count += changes; else stream_count -= changes;
                }
                changed.Reset();
            }
        }
    }
    if (streaming) {
        if (!ok || !p.Exec("COMMIT")) { p.Exec("ROLLBACK"); p.error=ERROR_DATABASE_FAILURE; p.Notify(); return false; }
        p.related.swap(related);
        p.related_count = p.related.size();
        p.raw=stream_raw; p.RefreshPages(stream_count); p.Notify(); return true;
    }
    // Rebuild only the compact display order; unchanged bodies and hit rows
    // stay in the disk spool. Page caches remain bounded after every mutation.
    ok = ok && p.Exec("DELETE FROM visible");
    Statement rows(p.db, ("SELECT name,path,size,mtime,seq FROM hits ORDER BY " + order).c_str());
    Statement visible(p.db,"INSERT INTO visible(pos,seq) VALUES(?1,?2)");
    size_t count = 0, raw = 0;
    int rc = SQLITE_DONE;
    while (ok && rows.p && (rc=sqlite3_step(rows.p)) == SQLITE_ROW) {
        ++raw;
        if (!p.filter || p.filter(ReadEntry(rows.p))) {
            visible.Int(1,count++); visible.Int(2,static_cast<uint64_t>(sqlite3_column_int64(rows.p,4)));
            ok=visible.Step(); visible.Reset();
        }
    }
    ok = ok && rows.p && rc == SQLITE_DONE;
    if (!ok || !p.Exec("COMMIT")) { p.Exec("ROLLBACK"); p.error=ERROR_DATABASE_FAILURE; return false; }
    p.order=std::move(order); p.raw=raw;
    p.RefreshPages(count);
    p.Notify(); return true;
}
size_t ContentResultStore::RawCount() const { return impl_->raw; }
size_t ContentResultStore::RelatedCount() const { return impl_->related_count; }
bool ContentResultStore::RelatedExpanded() const { return impl_->expanded; }
void ContentResultStore::ShowRelated(bool show, Filter filter) {
    impl_->expanded = show;
    SetFilter(std::move(filter));
}
bool ContentResultStore::SameContents(const ContentResultStore& other, HANDLE cancel) const {
    if (this == &other) return true;
    auto& a = *impl_; auto& b = *other.impl_;
    std::scoped_lock lock(a.io, b.io);
    if (a.error || b.error || a.raw != b.raw) return false;
    if (!a.raw) return true;
    if (!a.Open() || !b.Open()) return false;
    constexpr auto sql = "SELECT name,path,size,mtime,line,snippet,file_id FROM hits ORDER BY seq";
    Statement left(a.db, sql), right(b.db, sql);
    if (!left.p || !right.p) return false;
    while (!cancel || WaitForSingleObject(cancel, 0) != WAIT_OBJECT_0) {
        const int l = sqlite3_step(left.p), r = sqlite3_step(right.p);
        if (l != r) return false;
        if (l == SQLITE_DONE) return true;
        if (l != SQLITE_ROW) return false;
        for (int i : {0, 1, 5}) if (Column(left.p, i) != Column(right.p, i)) return false;
        for (int i : {2, 3, 4, 6})
            if (sqlite3_column_int64(left.p, i) != sqlite3_column_int64(right.p, i)) return false;
    }
    return false;
}
uint64_t ContentResultStore::Revision() const { return impl_->revision; }
uint64_t ContentResultStore::OrderRevision() const { return impl_->page_epoch; }
DWORD ContentResultStore::Error() const { return impl_->error; }
bool ContentResultStore::Filtering() const { return impl_->filtering; }
bool ContentResultStore::Sorting() const { return impl_->sorting; }
bool ContentResultStore::Get(size_t index,Row& row) const {
    {
        std::lock_guard lock(impl_->mu);
        const auto found=impl_->pages.find(index/kPageSize);
        if(found!=impl_->pages.end() && index%kPageSize<found->second.size()) {
            if (found->first != impl_->displayed) {
                impl_->previous_displayed = impl_->displayed;
                impl_->displayed = found->first;
            }
            row=found->second[index%kPageSize]; return true;
        }
    }
    Prefetch(index); return false;
}
bool ContentResultStore::Ready(size_t index) const {
    std::lock_guard lock(impl_->mu);
    const auto found=impl_->pages.find(index/kPageSize);
    return found!=impl_->pages.end() && index%kPageSize<found->second.size();
}
void ContentResultStore::Prefetch(size_t index) const {
    if(index>=Count() || Filtering()) return;
    const auto page=index/kPageSize;
    const auto epoch=impl_->page_epoch.load();
    {
        std::lock_guard lock(impl_->mu);
        const auto found=impl_->pages.find(page);
        if((found!=impl_->pages.end() && index%kPageSize<found->second.size()) || impl_->pending.contains(page) || impl_->pending.size()>=kCachePages) return;
        impl_->pending.insert(page);
    }
    impl_->Enqueue([state=impl_,page,epoch]{state->Load(page,epoch);});
}
void ContentResultStore::SetFilter(Filter filter) {
    const auto epoch=++impl_->filter_epoch;
    { std::lock_guard lock(impl_->mu); ++impl_->page_epoch; impl_->pending.clear(); }
    impl_->filtering=true;
    impl_->Enqueue([p=impl_,epoch,filter=std::move(filter)]() mutable {
        {
            std::lock_guard lock(p->io);
            if(epoch!=p->filter_epoch || p->stopping) return;
            if(!p->Open() || !p->MaterializeVisible() || !p->Exec("BEGIN; DELETE FROM visible;")) { p->error=ERROR_DATABASE_FAILURE; p->filtering=false; p->Notify(); return; }
            Statement read(p->db,("SELECT name,path,size,mtime,seq FROM hits ORDER BY " + p->order).c_str());
            Statement write(p->db,"INSERT INTO visible VALUES(?1,?2)");
            size_t count=0; int rc=SQLITE_DONE; bool ok=read.p && write.p;
            while(ok && !p->stopping && epoch==p->filter_epoch && (rc=sqlite3_step(read.p))==SQLITE_ROW) {
                if (!p->expanded && !p->related.empty() && p->related.contains(Column(read.p,1))) continue;
                if(!filter || filter(ReadEntry(read.p))) {
                    write.Int(1,count++); write.Int(2,static_cast<uint64_t>(sqlite3_column_int64(read.p,4)));
                    ok=write.Step(); write.Reset();
                }
            }
            if(!ok || rc!=SQLITE_DONE || epoch!=p->filter_epoch || p->stopping) {
                p->Exec("ROLLBACK");
                if(epoch==p->filter_epoch && !p->stopping) p->error=ERROR_DATABASE_FAILURE;
            }
            else if(p->Exec("COMMIT")) {
                p->filter=std::move(filter);
                std::lock_guard cache(p->mu); ++p->page_epoch; p->pages.clear(); p->lru.clear(); p->pending.clear(); p->count=count;
            } else {p->Exec("ROLLBACK");p->error=ERROR_DATABASE_FAILURE;}
            if(epoch==p->filter_epoch) p->filtering=false;
        }
        p->Notify();
    });
    impl_->Notify();
}
void ContentResultStore::SetSort(ContentResultSort sort, bool descending) {
    const auto order=SortOrder(sort,descending,impl_->stream_order);
    uint64_t epoch;
    {
        std::lock_guard lock(impl_->mu);
        impl_->requested_order=order;
        epoch=++impl_->sort_epoch;
        impl_->sorting=true;
    }
    impl_->Enqueue([p=impl_,order,epoch] {
        std::lock_guard lock(p->io);
        if (p->stopping || epoch!=p->sort_epoch) return;
        // Sort only identities already admitted by the current filter. No body
        // matching or filter callback is needed for a direction change.
        if (!p->Open() || !p->MaterializeVisible() || !p->Exec("BEGIN; CREATE TEMP TABLE sorted(pos INTEGER PRIMARY KEY,seq INTEGER);")) {
            p->Exec("ROLLBACK"); p->error=ERROR_DATABASE_FAILURE;
            p->FinishSort(epoch);
            p->Notify(); return;
        }
        Statement read(p->db,("SELECT seq FROM hits WHERE seq IN (SELECT seq FROM visible) ORDER BY "+order).c_str());
        Statement write(p->db,"INSERT INTO sorted VALUES(?1,?2)");
        struct SortProgress { Impl* state; uint64_t epoch; } progress{p.get(),epoch};
        sqlite3_progress_handler(p->db,4096,[](void* context) {
            const auto& current=*static_cast<SortProgress*>(context);
            return current.state->stopping || current.epoch!=current.state->sort_epoch ? 1 : 0;
        },&progress);
        size_t count=0; int rc=SQLITE_DONE; bool ok=read.p && write.p;
        while (ok && !p->stopping && epoch==p->sort_epoch && (rc=sqlite3_step(read.p))==SQLITE_ROW) {
            write.Int(1,count++); write.Int(2,static_cast<uint64_t>(sqlite3_column_int64(read.p,0)));
            ok=write.Step(); write.Reset();
        }
        sqlite3_progress_handler(p->db,0,nullptr,nullptr);
        ok=ok && rc==SQLITE_DONE && p->Exec("DELETE FROM visible; INSERT INTO visible SELECT pos,seq FROM sorted; DROP TABLE sorted;");
        {
            std::lock_guard cache(p->mu);
            if (p->stopping || epoch!=p->sort_epoch) { p->Exec("ROLLBACK"); return; }
            ok=ok && p->Exec("COMMIT");
        }
        if (!ok) {
            p->Exec("ROLLBACK"); p->error=ERROR_DATABASE_FAILURE;
            p->FinishSort(epoch);
            p->Notify(); return;
        }
        p->order=order;
        p->RefreshPages(count);
        p->FinishSort(epoch);
        p->Notify();
    });
}
void ContentResultStore::Resolve(std::vector<int> indices,bool all,size_t count,std::function<void(Selection)> complete,uint64_t expected_order,ResolveMode mode) {
    const auto epoch=expected_order == UINT64_MAX ? impl_->page_epoch.load() : expected_order;
    impl_->Enqueue([p=impl_,indices=std::move(indices),all,count,epoch,mode,complete=std::move(complete)]() mutable {
        Selection result;
        {
            std::lock_guard lock(p->io);
            if(p->stopping || epoch!=p->page_epoch || !p->Open()) result.error=ERROR_CANCELLED;
            else {
                Statement read(p->db,p->RowsQuery(mode).c_str());
                const auto add = [&](size_t index) {
                    if (mode == ResolveMode::FileActions)
                        result.files.emplace_hint(result.files.end(), index, ReadRow(read.p));
                    else result.rows.emplace_back(index, ReadRow(read.p));
                };
                if(!read.p) result.error=ERROR_DATABASE_FAILURE;
                else if(all) {
                    read.Int(1,0); read.Int(2,count); size_t index=0; int rc=SQLITE_DONE;
                    while(!p->stopping && (rc=sqlite3_step(read.p))==SQLITE_ROW) add(index++);
                    if(rc!=SQLITE_DONE || index!=count) result.error=ERROR_DATABASE_FAILURE;
                } else for(int index:indices) {
                    if(index<0 || p->stopping) { result.error=ERROR_CANCELLED; break; }
                    read.Int(1,static_cast<size_t>(index)); read.Int(2,static_cast<size_t>(index)+1);
                    if(sqlite3_step(read.p)!=SQLITE_ROW) { result.error=ERROR_DATABASE_FAILURE; break; }
                    add(static_cast<size_t>(index)); read.Reset();
                }
            }
        }
        complete(std::move(result));
    });
}
void ContentResultStore::ReleaseFiles(FileRows& files) {
    if (files.size() <= kPageSize) { files.clear(); return; }
    // Reclaim large selections on the existing worker after the command returns.
    impl_->Enqueue([retired=std::exchange(files, FileRows{})]() mutable { retired.clear(); });
}
void ContentResultStore::FindPaths(std::vector<std::wstring> paths, std::function<void(std::vector<int>)> complete) {
    const auto epoch=impl_->page_epoch.load();
    impl_->Enqueue([p=impl_,paths=std::move(paths),epoch,complete=std::move(complete)] {
        std::vector<int> indices;
        {
            std::lock_guard lock(p->io);
            if (!p->stopping && epoch==p->page_epoch && p->Open()) {
                Statement read(p->db,"SELECT v.pos FROM visible v JOIN hits h ON h.seq=v.seq WHERE h.path=?1 LIMIT 1");
                if (read.p) for (const auto& path : paths) {
                    read.Text(1,path);
                    if (sqlite3_step(read.p)==SQLITE_ROW) indices.push_back(sqlite3_column_int(read.p,0));
                    read.Reset();
                }
            }
        }
        complete(std::move(indices));
    });
}
void ContentResultStore::FindPath(std::wstring path,std::function<void(int)> complete) {
    const auto epoch=impl_->page_epoch.load();
    impl_->Enqueue([p=impl_,path=std::move(path),epoch,complete=std::move(complete)] {
        int index=-1;
        {
            std::lock_guard lock(p->io);
            if(!p->stopping && epoch==p->page_epoch && p->Open()) {
                Statement read(p->db,"SELECT v.pos FROM visible v JOIN hits h ON h.seq=v.seq WHERE h.path=?1 LIMIT 1");
                if(read.p) {read.Text(1,path);if(sqlite3_step(read.p)==SQLITE_ROW) index=sqlite3_column_int(read.p,0);}
            }
        }
        complete(index);p->Notify();
    });
}
void ContentResultStore::FindIdentity(uint64_t file_id,std::function<void(int)> complete) {
    const auto epoch=impl_->page_epoch.load();
    impl_->Enqueue([p=impl_,file_id,epoch,complete=std::move(complete)] {
        int index=-1;
        {
            std::lock_guard lock(p->io);
            if(!p->stopping && epoch==p->page_epoch && p->Open()) {
                Statement read(p->db,"SELECT v.pos FROM visible v JOIN hits h ON h.seq=v.seq WHERE h.file_id=?1 AND h.file_id<>0 LIMIT 1");
                if(read.p) {read.Int(1,file_id);if(sqlite3_step(read.p)==SQLITE_ROW) index=sqlite3_column_int(read.p,0);}
            }
        }
        complete(index);p->Notify();
    });
}
void ContentResultStore::Match(Filter filter,std::function<void(Selection)> complete) {
    impl_->Enqueue([p=impl_,filter=std::move(filter),complete=std::move(complete)] {
        Selection result;
        {
            std::lock_guard lock(p->io);
            if(!p->Open()) result.error=ERROR_DATABASE_FAILURE;
            else {
                Statement read(p->db,"SELECT h.name,h.path,h.size,h.mtime,v.pos FROM visible v JOIN hits h ON h.seq=v.seq ORDER BY v.pos");
                int rc=SQLITE_DONE;
                if(!read.p) result.error=ERROR_DATABASE_FAILURE;
                else {
                    while(!p->stopping && (rc=sqlite3_step(read.p))==SQLITE_ROW)
                        if(!filter || filter(ReadEntry(read.p))) result.matches.push_back(sqlite3_column_int(read.p,4));
                    if(rc!=SQLITE_DONE) result.error=ERROR_CANCELLED;
                }
            }
        }
        complete(std::move(result));
    });
}
void ContentResultStore::Sum(std::vector<int> indices,bool all,size_t count,std::function<void(uint64_t,DWORD)> complete) {
    const auto epoch=impl_->page_epoch.load();
    impl_->Enqueue([p=impl_,indices=std::move(indices),all,count,epoch,complete=std::move(complete)] {
        uint64_t bytes=0;DWORD error=0;
        {
            std::lock_guard lock(p->io);
            if(epoch!=p->page_epoch || !p->Open()) error=ERROR_CANCELLED;
            else {
                Statement read(p->db,all ? "SELECT sum(h.size) FROM visible v JOIN hits h ON h.seq=v.seq WHERE v.pos<?1" : "SELECT h.size FROM visible v JOIN hits h ON h.seq=v.seq WHERE v.pos=?1");
                if(!read.p) error=ERROR_DATABASE_FAILURE;
                else if(all) { read.Int(1,count);if(sqlite3_step(read.p)==SQLITE_ROW) bytes=static_cast<uint64_t>(sqlite3_column_int64(read.p,0));else error=ERROR_DATABASE_FAILURE; }
                else for(int index:indices) {
                    if(p->stopping) {error=ERROR_CANCELLED;break;}
                    read.Int(1,static_cast<size_t>(index));
                    if(sqlite3_step(read.p)==SQLITE_ROW) bytes+=static_cast<uint64_t>(sqlite3_column_int64(read.p,0));else error=ERROR_DATABASE_FAILURE;
                    read.Reset();
                }
            }
        }
        complete(bytes,error);p->Notify();
    });
}
size_t ContentResultStore::CachedRows() const {
    std::lock_guard lock(impl_->mu); size_t count=0;
    for(const auto& pair:impl_->pages) count+=pair.second.size();
    return count;
}
std::wstring ContentResultStore::CachePath() const { std::lock_guard lock(impl_->io); return impl_->path; }
} // namespace pulse::index
