// RAII C++ wrapper over the yrs C FFI (client/vendor/y-crdt, yffi crate).
// yrs is the Rust port of Yjs and shares its binary update format, which is
// what makes a C++ client wire-compatible with the Node sync server (C2).
//
// Threading: all methods are message-thread only. The engine never touches
// the doc — it reads C1 snapshots produced by the Compiler.
//
// Outgoing-update strategy: the yffi update observer does not expose the
// transaction origin, so instead of filtering an observer stream we keep a
// "last synced" state vector and send diffSince(lastSynced) after local
// edits (SyncSession). Yjs updates are idempotent, so overlap is harmless.
#pragma once

extern "C" {
#include <libyrs.h>
}

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace daw::crdt
{

using Bytes = std::vector<uint8_t>;

class YrsDoc
{
public:
    YrsDoc() : doc_(ydoc_new()) {}
    ~YrsDoc() { ydoc_destroy(doc_); }
    YrsDoc(const YrsDoc&) = delete;
    YrsDoc& operator=(const YrsDoc&) = delete;

    YDoc* raw() const { return doc_; }

    /** Run a local mutation inside a single write transaction tagged with the
        C2 author origin ("user:<id>"). The callback receives the open txn. */
    void transact(const std::string& authorOrigin, const std::function<void(YTransaction*)>& fn)
    {
        YTransaction* txn = ydoc_write_transaction(
            doc_, (uint32_t) authorOrigin.size(), authorOrigin.c_str());
        fn(txn);
        ytransaction_commit(txn);
    }

    /** Apply a remote binary update (Yjs v1 encoding). Returns yffi error code, 0 = ok. */
    uint8_t applyUpdate(const Bytes& update)
    {
        YTransaction* txn = ydoc_write_transaction(doc_, 6, "remote");
        const uint8_t err = ytransaction_apply(txn, (const char*) update.data(),
                                               (uint32_t) update.size());
        ytransaction_commit(txn);
        return err;
    }

    Bytes stateVector() const
    {
        YTransaction* txn = ydoc_read_transaction(doc_);
        uint32_t len = 0;
        char* buf = ytransaction_state_vector_v1(txn, &len);
        Bytes out((const uint8_t*) buf, (const uint8_t*) buf + len);
        ybinary_destroy(buf, len);
        ytransaction_commit(txn);
        return out;
    }

    /** Delta of everything this doc knows that `sv` doesn't. Empty sv = full state. */
    Bytes diffSince(const Bytes& sv) const
    {
        YTransaction* txn = ydoc_read_transaction(doc_);
        uint32_t len = 0;
        char* buf = ytransaction_state_diff_v1(
            txn, sv.empty() ? nullptr : (const char*) sv.data(), (uint32_t) sv.size(), &len);
        Bytes out((const uint8_t*) buf, (const uint8_t*) buf + len);
        ybinary_destroy(buf, len);
        ytransaction_commit(txn);
        return out;
    }

    /** Root-level Y.Map branch (creates it lazily, as in Yjs doc.getMap). */
    Branch* rootMap(const char* name) { return ymap(doc_, name); }

    /** Nested Y.Map under `parent` at `key`; nullptr if absent / not a map. */
    static Branch* childMap(Branch* parent, YTransaction* txn, const char* key)
    {
        YOutput* out = ymap_get(parent, txn, key);
        if (out == nullptr) return nullptr;
        Branch* b = youtput_read_ymap(out);
        youtput_destroy(out);
        return b;
    }

    /** JSON of a value under a map key (caller parses). Empty if absent. */
    static std::string jsonAt(Branch* map, YTransaction* txn, const char* key)
    {
        char* s = ymap_get_json(map, txn, key);
        if (s == nullptr) return {};
        std::string out(s);
        ystring_destroy(s);
        return out;
    }

    YTransaction* readTxn() const { return ydoc_read_transaction(doc_); }
    static void closeTxn(YTransaction* txn) { ytransaction_commit(txn); }

private:
    YDoc* doc_;
};

} // namespace daw::crdt
