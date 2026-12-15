#include "semantic.h"
#include "runtime.h"
#include "semantic_store.h"
#include "../search_trace.h"
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <deque>
#include <mutex>
#include <numeric>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>

namespace pulse::index::enhanced {
namespace {
using Tokens = std::vector<int64_t>;

struct Encoder {
    // Parallelize across short passages, not inside each matrix multiply.
    Ort::Session model = Model(L"bge-zh-int8.onnx", 1);
    Ort::MemoryInfo cpu = Ort::MemoryInfo::CreateCpu(OrtDeviceAllocator, OrtMemTypeDefault);
    std::unordered_map<std::wstring, int64_t> vocab;
    BCRYPT_ALG_HANDLE sha = nullptr;
    Cache vectors;
    SemanticStore store;

    Encoder() {
        int64_t index = 0;
        for (auto& word : Words(L"vocab.txt")) vocab.emplace(std::move(word), index++);
        if (vocab.at(L"[UNK]") != 100 || vocab.at(L"[CLS]") != 101 || vocab.at(L"[SEP]") != 102)
            throw std::runtime_error("invalid BGE vocabulary");
        BCryptOpenAlgorithmProvider(&sha, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
    }
    ~Encoder() { if (sha) BCryptCloseAlgorithmProvider(sha, 0); }

    // Only digests and embeddings survive a change of query. Never use the
    // cache as evidence that the current user can still read a file.
    bool Key(std::wstring_view text, Digest& key) const {
        BCRYPT_HASH_HANDLE hash = nullptr;
        const bool valid = sha && BCryptCreateHash(sha, &hash, nullptr, 0, nullptr, 0, 0) >= 0 &&
            BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(text.data())),
                           static_cast<ULONG>(text.size() * sizeof(wchar_t)), 0) >= 0 &&
            BCryptFinishHash(hash, key.data(), static_cast<ULONG>(key.size()), 0) >= 0;
        if (hash) BCryptDestroyHash(hash);
        return valid;
    }
    void Word(std::wstring_view word, Tokens& tokens) const {
        if (word.size() > 100) { tokens.push_back(100); return; }
        const auto before = tokens.size();
        for (size_t start = 0; start < word.size();) {
            size_t end = word.size();
            for (; end > start; --end) {
                std::wstring key = start ? L"##" : L"";
                key.append(word.substr(start, end - start));
                const auto found = vocab.find(key);
                if (found != vocab.end()) { tokens.push_back(found->second); break; }
            }
            if (start == end) { tokens.resize(before); tokens.push_back(100); return; }
            start = end;
        }
    }
    Tokens Tokenize(std::wstring_view text) const {
        Tokens result;
        std::wstring word;
        auto flush = [&] { Word(word, result); word.clear(); };
        for (const auto c : text) {
            WORD kind = 0;
            GetStringTypeW(CT_CTYPE1, &c, 1, &kind);
            if (kind & C1_SPACE) flush();
            else if (!c || c == 0xfffd || (kind & C1_CNTRL)) continue;
            else if ((c >= 0x3400 && c <= 0x9fff) || (c >= 0xf900 && c <= 0xfaff) ||
                     (kind & C1_PUNCT) || (c >= 0x3001 && c <= 0x303f)) {
                flush();
                Word(std::wstring_view(&c, 1), result);
            } else word.push_back(static_cast<wchar_t>(towlower(c)));
        }
        flush();
        return result;
    }
    Vector Embed(Tokens tokens) {
        if (tokens.size() > 510) tokens.resize(510);
        tokens.insert(tokens.begin(), 101);
        tokens.push_back(102);
        Tokens mask(tokens.size(), 1), type(tokens.size());
        const int64_t shape[]{1, static_cast<int64_t>(tokens.size())};
        const char* inputs[]{"input_ids", "attention_mask", "token_type_ids"};
        const char* outputs[]{"last_hidden_state"};
        auto tensor = [&](Tokens& values) {
            return Ort::Value::CreateTensor<int64_t>(cpu, values.data(), values.size(), shape, 2);
        };
        Ort::Value args[]{tensor(tokens), tensor(mask), tensor(type)};
        auto result = model.Run(Ort::RunOptions{nullptr}, inputs, args, 3, outputs, 1);
        Vector value{};
        const auto info = result[0].GetTensorTypeAndShapeInfo();
        if (info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
            info.GetElementCount() != tokens.size() * value.size()) throw std::runtime_error("invalid embedding");
        std::copy_n(result[0].GetTensorData<float>(), value.size(), value.begin());
        const float norm = std::sqrt(std::inner_product(value.begin(), value.end(), value.begin(), 0.f));
        if (!(norm > 0) || !std::isfinite(norm)) throw std::runtime_error("empty embedding");
        for (auto& v : value) v /= norm;
        return value;
    }

    struct Job {
        std::wstring_view text;
        Embedding* output;
        float priority = 0;
    };

    // Schedule likely matches first. Reward rare shared characters and give
    // distinctive passages a chance even when the query uses different words.
    // These weights never enter the model score or the final ranking.
    static void Prioritize(std::vector<Job>& jobs, std::wstring_view question, size_t count) {
        struct Term { unsigned short frequency = 0, seen = 0; bool wanted = false; };
        std::vector<Term> terms(65536);
        for (auto c : question) terms[towlower(c)].wanted = true;
        unsigned short pass = 0;
        for (const auto& job : jobs) {
            ++pass;
            for (auto c : job.text) {
                auto& term = terms[towlower(c)];
                if (std::exchange(term.seen, pass) != pass) ++term.frequency;
            }
        }
        for (auto& job : jobs) {
            ++pass;
            float rarity = 0;
            size_t distinct = 0;
            for (auto c : job.text) {
                auto& term = terms[towlower(c)];
                if (std::exchange(term.seen, pass) == pass) continue;
                const float weight = std::log(static_cast<float>(jobs.size() + 1) / term.frequency);
                if (term.wanted) job.priority += weight;
                if (c > 127 || iswalpha(c)) rarity += weight;
                ++distinct;
            }
            if (distinct) job.priority += rarity / static_cast<float>(distinct);
        }
        std::partial_sort(jobs.begin(), jobs.begin() + count, jobs.end(),
            [](const Job& a, const Job& b) { return a.priority > b.priority; });
        jobs.resize(count);
    }
    void Encode(const std::vector<Job>& jobs, const std::atomic<bool>& cancelled) {
        if (jobs.empty()) return;
        std::atomic<size_t> next{0};
        std::atomic<bool> failed{false};
        auto work = [&] {
            try {
                while (!cancelled && !failed) {
                    const auto i = next.fetch_add(1, std::memory_order_relaxed);
                    if (i >= jobs.size()) break;
                    auto* output = jobs[i].output;
                    auto ids = Tokenize(jobs[i].text);
                    if (!ids.empty()) output->value = Embed(std::move(ids));
                    // Only completed jobs may be reused after cancellation.
                    output->ready = true;
                }
            } catch (...) { failed = true; }
        };
        {
            // Count the caller and leave half the logical CPUs available.
            // Require a few short passages per worker to amortize thread startup.
            constexpr size_t max_workers = 8;
            const size_t budget = (std::max)(1u, std::thread::hardware_concurrency() / 2);
            MEMORYSTATUSEX memory{};
            memory.dwLength = sizeof(memory);
            const size_t slots = GlobalMemoryStatusEx(&memory)
                ? (std::max)(1ull, memory.ullAvailPhys / (256ull << 20)) : 2;
            const auto count = (std::min)({max_workers, budget, slots, (jobs.size() + 2) / 3});
            std::array<std::jthread, max_workers - 1> workers;
            for (size_t i = 1; i < count && !cancelled && !failed; ++i) {
                try { workers[i - 1] = std::jthread(work); }
                catch (const std::system_error&) { break; }
            }
            work();
        }
        if (failed) throw std::runtime_error("semantic inference failed");
    }
};

} // namespace

struct Session {
    std::timed_mutex gate;
    std::unique_ptr<Encoder> encoder;

    void EnsureEncoder(size_t count) {
        if (encoder) return;
        encoder = std::make_unique<Encoder>();
        TraceSearch("semantic_model_ready", count);
    }

    void Flush(const std::atomic<bool>& cancelled) {
        // Never hold the gate across a callback or wait behind a newer query.
        std::unique_lock lock(gate, std::try_to_lock);
        if (lock && encoder) encoder->store.Save(encoder->vectors, encoder->sha, cancelled);
    }
};
std::shared_ptr<Session> NewSession() {
    try { return std::make_shared<Session>(); }
    catch (const std::bad_alloc&) { return {}; }
}

namespace {
struct Document {
    std::wstring path, version, body;
    uint64_t size, modified;
    size_t next = 0;
};
struct Passage {
    size_t doc, start, length;
    const Embedding* embedding = nullptr;
    float score = 0;
};
float Similarity(const Vector& a, const Vector& b) {
    // Independent accumulators let the compiler vectorize the ranking loop.
    return std::transform_reduce(a.begin(), a.end(), b.begin(), 0.f);
}

// Retain a bounded sample for the duration of this query only. Keep scanning
// the entire scope for literal hits even when the inference budget is full.
struct Candidates {
    std::mutex mutex;
    std::vector<Document> docs;
    std::jthread loading;
    Vector query{};
    bool embedded = false;
    size_t remaining = 2 * 1024 * 1024;
    bool limited = false;
    void Add(Session* session, const std::atomic<bool>& cancelled,
             const std::wstring& path, uint64_t bytes, uint64_t modified,
             const std::wstring& version, std::wstring_view text) {
        if (text.empty()) return;
        std::lock_guard lock(mutex);
        if (!remaining || docs.size() >= kMaxPassages) { limited = true; return; }
        const size_t count = (std::min)({remaining, text.size(), size_t{16384}});
        if (count < text.size()) limited = true;
        docs.push_back({path, version, std::wstring(text.substr(0, count)), bytes, modified});
        remaining -= count;
        // Overlap a cold model load with the rest of a large semantic scan.
        // Small folders, literal-only requests and warm sessions need no worker.
        if (session && docs.size() == 32 && !cancelled) {
            std::unique_lock guard(session->gate, std::try_to_lock);
            if (!guard || session->encoder) return;
            guard.unlock();
            try {
                loading = std::jthread([session, &cancelled] {
                    std::unique_lock lock(session->gate, std::try_to_lock);
                    if (lock && !cancelled) {
                        try { session->EnsureEncoder(32); }
                        catch (...) {} // Rank retries and reports model errors.
                    }
                });
            } catch (const std::system_error&) {} // Fall back to synchronous loading.
        }
    }
    std::vector<Passage> Split() {
        std::vector<Passage> parts;
        for (auto& doc : docs) {
            doc.next = 0;
            // Workbook extraction emits sheet names before cell text. Leave
            // exact search untouched, but don't embed a default tab caption.
            const auto end = doc.body.find_first_of(L"\r\n");
            if (end != doc.body.npos && end >= 5 && end <= 12 &&
                doc.body.starts_with(L"Sheet") && doc.body.find_first_not_of(L"0123456789", 5) == end &&
                doc.body.find_first_not_of(L" \r\n\t", end) != doc.body.npos &&
                doc.path.size() >= 5 && _wcsicmp(doc.path.c_str() + doc.path.size() - 5, L".xlsx") == 0)
                doc.next = end;
        }
        // Round-robin prevents one long PDF consuming the whole inference budget.
        bool more = true;
        while (more) {
            more = false;
            for (size_t i = 0; i < docs.size(); ++i) {
                auto& doc = docs[i];
                const auto start = doc.body.find_first_not_of(L" \r\n\t", doc.next);
                if (start == std::wstring::npos) continue;
                if (parts.size() >= kMaxPassages) { limited = true; return parts; }
                const auto end = (std::min)(doc.body.size(), start + 96);
                const auto boundary = doc.body.find_last_of(L"。！？；\r\n", end - 1);
                const bool split = end < doc.body.size() && boundary != std::wstring::npos && boundary >= start + 24;
                auto stop = split ? boundary + 1 : end;
                // Keep the final sentence of long reports searchable on its
                // own instead of mixing it into an unrelated template block.
                if (end == doc.body.size() && start && end - start > 40) {
                    const auto last = doc.body.find_last_of(L"。！？；\r\n", end - 21);
                    if (last != doc.body.npos && last >= start + 16) stop = last + 1;
                }
                parts.push_back({i, start, stop - start});
                doc.next = !split && end < doc.body.size() ? stop - 16 : stop;
                more |= doc.next < doc.body.size();
            }
        }
        return parts;
    }
    std::vector<ContentHit> Rank(std::wstring_view question, const ContentTaskCache& cache,
            const std::atomic<bool>& cancelled, size_t maximum, Session& session, bool& preview, bool related) {
        const bool can_preview = std::exchange(preview, false);
        auto parts = Split();
        if (parts.empty() || cancelled) return {};
        std::unique_lock lock(session.gate, std::defer_lock);
        while (!lock.try_lock_for(std::chrono::milliseconds(15))) if (cancelled) return {};
        if (cancelled) return {};
        session.EnsureEncoder(parts.size());
        auto& encoder = *session.encoder;
        if (!embedded) {
            auto tokens = encoder.Tokenize(question);
            if (tokens.empty() || cancelled) return {};
            query = encoder.Embed(std::move(tokens));
            embedded = true;
        }
        // The session gate serializes queries. Move reusable nodes into this
        // query's cache so sorting moves pointers, not 2 KiB vectors. Unread
        // files never supply hits. Repeated paragraphs share one inference.
        std::vector<Encoder::Job> jobs;
        jobs.reserve(parts.size());
        Cache batch;
        std::deque<Embedding> uncached;
        for (auto& p : parts) {
            if (cancelled) return {};
            const auto text = std::wstring_view(docs[p.doc].body).substr(p.start, p.length);
            Digest key{};
            Embedding* output;
            if (encoder.Key(text, key)) {
                auto prior = encoder.vectors.extract(key);
                if (prior) output = &batch.insert(std::move(prior)).position->second;
                else {
                    auto [it, inserted] = batch.try_emplace(key);
                    output = &it->second;
                    if (!inserted) { p.embedding = output; continue; }
                }
            } else output = &uncached.emplace_back();
            p.embedding = output;
            if (!output->ready) jobs.push_back({text, output});
        }
        encoder.vectors.swap(batch);
        const bool removed = !batch.empty();
        batch.clear();
        encoder.store.Restore(encoder.vectors, encoder.sha, cancelled);
        std::erase_if(jobs, [](const auto& job) { return job.output->ready; });
        if (removed || !jobs.empty()) encoder.store.MarkDirty();
        constexpr size_t first_batch = 24;
        if (can_preview && jobs.size() >= 128 && uncached.empty() && !cancelled) {
            Encoder::Prioritize(jobs, question, first_batch);
            preview = true;
        }
        TraceSearch("semantic_encode_passages", jobs.size());
        encoder.Encode(jobs, cancelled);
        if (cancelled) return {};
        if (preview) std::erase_if(parts, [](const Passage& p) { return !p.embedding->ready; });
        if (parts.empty() || cancelled) return {};
        for (auto& p : parts) p.score = Similarity(p.embedding->value, query);
        const auto better = [](const auto& a, const auto& b) { return a.score > b.score; };
        // Discount boilerplate that also scores highly against unrelated files.
        const auto top = parts.begin() + (std::min)(size_t{64}, parts.size());
        std::partial_sort(parts.begin(), top, parts.end(), better);
        for (auto it = parts.begin(); it != top && !cancelled; ++it) {
            std::array<float, 8> nearest{};
            const auto step = (parts.size() + 2047) / 2048;
            for (size_t j = 0; j < parts.size(); j += step) {
                if (it->doc == parts[j].doc) continue;
                auto low = std::min_element(nearest.begin(), nearest.end());
                *low = (std::max)(*low, Similarity(it->embedding->value, parts[j].embedding->value));
            }
            it->score -= .25f * std::accumulate(nearest.begin(), nearest.end(), 0.f) / nearest.size();
        }
        std::sort(parts.begin(), top, better);
        const auto& best = parts.front();
        constexpr float strong = .63f, margin = .08f;
        if (!preview) TraceSearch("semantic_rank_done", parts.size());
        const float floor = docs.size() < 9 ? .5f : .33f;
        if (best.score < floor) return {};
        if (preview) {
            const auto other = std::find_if(parts.begin() + 1, top,
                [&](const Passage& p) { return p.doc != best.doc; });
            // A sparse shortlist can make a weak match look distinctive. Require
            // both strong BGE cosine similarity and a clear lead after reranking.
            if (Similarity(best.embedding->value, query) < strong ||
                (other != top && best.score - other->score < margin)) return {};
            const auto& doc = docs[best.doc];
            if (cancelled || cache.version(doc.path) != doc.version) return {};
            TraceSearch("semantic_preview", parts.size());
            return {MakeCachedContentHit(doc.path, doc.size, doc.modified, doc.body, best.start)};
        }
        const float threshold = (std::max)(floor, best.score - margin);
        const bool short_keyword = question.size() >= 2 && question.size() <= 6 &&
            std::all_of(question.begin(), question.end(), [](wchar_t c) { return c >= 0x4e00 && c <= 0x9fff; });
        const auto credible = [&](const Passage& p) {
            const float cosine = Similarity(p.embedding->value, query);
            if (cosine >= strong) return true;
            // An isolated passage gets little boilerplate discount. Its
            // advantage over unrelated neighbours is weak evidence.
            if (docs.size() >= 9 && cosine - p.score < .125f) return false;
            if (!short_keyword) return true;
            // Individual Chinese characters can match unrelated senses.
            const auto text = std::wstring_view(docs[p.doc].body).substr(p.start, p.length);
            for (size_t i = 1; i < question.size(); ++i)
                if (text.find(question.substr(i - 1, 2)) != text.npos) return true;
            return false;
        };
        std::vector<ContentHit> result;
        for (auto it = parts.begin(); it != top && !cancelled; ++it) {
            if (it->score < floor) break;
            const bool weak = it->score < threshold || it->score < .38f || !credible(*it);
            if (weak && !related) continue;
            const auto& doc = docs[it->doc];
            if (std::any_of(result.begin(), result.end(), [&](const auto& hit) { return hit.path == doc.path; }) ||
                cache.version(doc.path) != doc.version) continue;
            result.push_back(MakeCachedContentHit(doc.path, doc.size, doc.modified, doc.body, it->start));
            if (weak) result.back().group = kRelatedContentGroup;
            if (result.size() == 5 || result.size() == maximum) break;
        }
        std::stable_partition(result.begin(), result.end(),
            [](const ContentHit& hit) { return hit.group != kRelatedContentGroup; });
        return result;
    }
};
} // namespace

bool Search(const ContentIndexConfig& config, ContentSearchRequest request, std::wstring_view question,
            const std::atomic<bool>& cancelled, ContentTaskCache cache, ContentBatchCallback callback,
            ContentSessionOfficeCache* office, Session* session) {
    request.needle.assign(question);
    request.needles.clear();
    request.match_mode = ContentMatchMode::Phrase;
    Candidates candidates;
    // Identifiers, dates and prices must be exact.
    const bool infer = question.size() >= 2 && question.size() <= 510 &&
        question.find_first_of(L"0123456789０１２３４５６７８９") == question.npos;
    if (infer) cache.unmatched = [&](const auto&... args) { candidates.Add(session, cancelled, args...); };
    ContentSearchProgress initial;
    initial.generation = request.generation;
    bool exact = false, accepted = true;
    auto deliver = [&](ContentSearchProgress progress, std::vector<ContentHit> hits) {
        exact |= !hits.empty();
        // An unreadable neighbour must not suppress hits from validated files.
        // Keep the scan error on the terminal progress message.
        if (progress.done && infer && !exact && progress.error != ERROR_CANCELLED && !cancelled && accepted) {
            Session local;
            auto& active = session ? *session : local;
            bool ranked = false;
            auto batch = progress;
            batch.done = false;
            batch.error = ERROR_SUCCESS;
            ContentHit shown;
            try {
                bool preview = request.progressive_hits && request.task_scan;
                hits = candidates.Rank(question, cache, cancelled, request.maximum_hits, active, preview, request.related_hits);
                if (preview && !cancelled) {
                    // Rank releases the session gate before publishing. The full
                    // pass reuses completed vectors and revalidates every hit.
                    if (!hits.empty()) {
                        shown = hits.front();
                        if (!callback(batch, std::move(hits))) return accepted = false;
                        hits.clear();
                    }
                    preview = false;
                    hits = candidates.Rank(question, cache, cancelled, request.maximum_hits, active, preview, request.related_hits);
                }
                ranked = true;
                progress.truncated |= candidates.limited;
            } catch (const std::bad_alloc&) { progress.error = ERROR_NOT_ENOUGH_MEMORY; }
            catch (...) { progress.error = ERROR_INVALID_DATA; }
            if (cancelled) { hits.clear(); progress.error = ERROR_CANCELLED; }
            if (!shown.path.empty()) {
                if (!hits.empty() && hits.front().group == shown.group &&
                    hits.front().path == shown.path && hits.front().snippet == shown.snippet) {
                    hits.erase(hits.begin());
                } else {
                    // Retract and replace in a single update, including an empty final list.
                    shown.removed = true;
                    hits.insert(hits.begin(), std::move(shown));
                }
            }
            if (!hits.empty()) {
                batch.truncated = progress.truncated;
                if (!callback(batch, std::move(hits))) return accepted = false;
                hits.clear();
            }
            if (ranked && !cancelled) active.Flush(cancelled);
            if (cancelled) progress.error = ERROR_CANCELLED;
        }
        return accepted = accepted && callback(progress, std::move(hits));
    };
    return RunContentTaskSupplement(config, request, cancelled, cache, initial, 0, deliver, {}, nullptr, office) && accepted;
}
} // namespace pulse::index::enhanced
