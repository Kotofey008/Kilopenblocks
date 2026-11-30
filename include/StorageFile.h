#pragma once

// EXP1 page-store used by the original binary (StorageFile + PageCache + Journal).
// On-disk: page 0 header [magic pageSize pageCount freelist root headerBytes headerObjSize]
// Objects keyed by uint32 (EncodeWorldPos for chunks) stored as page chains; index is a B-tree.
// Journal file "<path>-journal" applied on Open for crash recovery.
//
// Reimplemented from recovered behaviour (1.3.3 symbols + compatible 2.0 layout).
// Magic EXP1 = 0x31505845. Default page size in binary: 0x400.

#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

class StorageFile {
public:
    static constexpr uint32_t kMagic = 0x31505845u;  // "EXP1"
    static constexpr int kHeaderSize = 0x1c;
    static constexpr int kCachePages = 0x200;
    static constexpr int kDefaultPageSize = 0x400;  // PageCache::Init(..., 0x400, ...)

    enum State { STATE_CLOSED = 0, STATE_OPEN = 1, STATE_TRANSACTION = 2, STATE_ERROR = 3 };

    StorageFile();
    ~StorageFile();

    // Create new file (deletes existing + journal). headerSize minimum kHeaderSize.
    bool Create(const char* fileName, int pageSize, int headerSize);
    // Open existing; applies leftover journal first.
    bool Open(const char* fileName, int pageSize);
    void Close();
    bool IsOpen() const { return state_ != STATE_CLOSED; }
    const std::string& GetFileName() const { return fileName_; }

    bool BeginTransaction();
    bool CommitTransaction();
    bool CancelTransaction();
    bool InTransaction() const {
        return state_ == STATE_TRANSACTION || state_ == STATE_ERROR;
    }

    bool GetHeaderObjectSize(int& size);
    bool GetHeaderObject(void* data, int& size);
    bool SetHeaderObject(const void* data, int size);

    bool GetObjectSize(uint32_t key, int& size);
    // size in/out: capacity on entry, bytes read on exit (0 = empty/missing)
    bool ReadObject(uint32_t key, void* data, int& size);
    bool WriteObject(uint32_t key, const void* data, int size);
    bool DeleteObject(uint32_t key);
    bool ObjectExists(uint32_t key, bool& exists);

    int GetPageSize() const { return pageSize_; }
    int GetNumPages();
    int GetFileSize();

    typedef void (*IOErrorCallback)(void* user);
    void SetIOErrorCallback(IOErrorCallback cb, void* user) {
        errorCallback_ = cb;
        errorUser_ = user;
    }

    // Apply and delete leftover <file>-journal (also called from Open).
    static void ApplyJournal(const char* fileName);

private:
    int32_t* GetPage(int index);
    int32_t* SetPage(int index);
    int NewPage();
    int ReleasePage(int index);
    void Error();
    bool ReadPage(int index, std::vector<int32_t>& page);
    bool FindElement(uint32_t key, int& value, bool& found);
    bool InsertElement(uint32_t key, int value);
    bool SplitLeafAndInsert(int page, uint32_t key, int value, uint32_t& splitKey, int& newPage);
    bool SplitNodeAndInsert(int page, uint32_t key, int child, uint32_t& splitKey, int& newPage);
    int Order() const { return (pageSize_ - 12) >> 3; }

    std::FILE* file_ = nullptr;
    std::string fileName_;
    int pageSize_ = 0;
    int state_ = STATE_CLOSED;
    std::map<int, std::vector<int32_t>> cache_;
    std::map<int, std::vector<int32_t>> dirty_;
    IOErrorCallback errorCallback_ = nullptr;
    void* errorUser_ = nullptr;
};
