#include "StorageFile.h"

#include <cstring>
#include <utility>
#include <vector>

namespace {

// Journal header magic — host recovery format (compatible with our ApplyJournal).
const uint32_t kJournalMagic = 0x314A424Bu;  // "KBJ1"

std::string JournalPath(const char* fileName) {
    return std::string(fileName) + "-journal";
}

long FileLength(std::FILE* f) {
    long pos = std::ftell(f);
    std::fseek(f, 0, SEEK_END);
    long size = std::ftell(f);
    std::fseek(f, pos, SEEK_SET);
    return size;
}

}  // namespace

StorageFile::StorageFile() {}
StorageFile::~StorageFile() { Close(); }

void StorageFile::Error() {
    state_ = STATE_ERROR;
    if (errorCallback_) errorCallback_(errorUser_);
}

void StorageFile::Close() {
    if (file_) std::fclose(file_);
    file_ = nullptr;
    cache_.clear();
    dirty_.clear();
    state_ = STATE_CLOSED;
}

bool StorageFile::Create(const char* fileName, int pageSize, int headerSize) {
    Close();
    std::remove(fileName);
    std::remove(JournalPath(fileName).c_str());
    if (pageSize < 32) return false;
    file_ = std::fopen(fileName, "w+b");
    if (!file_) return false;

    int bytes = headerSize < kHeaderSize ? kHeaderSize : headerSize;
    int pages = bytes / pageSize + (bytes % pageSize != 0 ? 1 : 0);
    int size = pages * pageSize;
    std::vector<int32_t> buffer((size_t)size / 4, 0);
    buffer[0] = (int32_t)kMagic;
    buffer[1] = pageSize;
    buffer[2] = pages;
    buffer[3] = -1;  // freelist
    buffer[4] = -1;  // B-tree root
    buffer[5] = size;
    buffer[6] = 0;   // header object size

    if (std::fwrite(buffer.data(), 1, (size_t)size, file_) != (size_t)size ||
        std::fflush(file_) != 0) {
        Close();
        std::remove(fileName);
        return false;
    }
    fileName_ = fileName;
    pageSize_ = pageSize;
    state_ = STATE_OPEN;
    return true;
}

void StorageFile::ApplyJournal(const char* fileName) {
    std::string journalName = JournalPath(fileName);
    std::FILE* journal = std::fopen(journalName.c_str(), "rb");
    if (!journal) return;

    uint32_t head[3] = {0, 0, 0};
    bool valid = std::fread(head, 4, 3, journal) == 3 && head[0] == kJournalMagic && head[1] >= 32;
    std::FILE* file = valid ? std::fopen(fileName, "r+b") : nullptr;
    if (file) {
        std::vector<unsigned char> page(head[1]);
        for (uint32_t i = 0; i < head[2]; ++i) {
            int32_t index = 0;
            if (std::fread(&index, 4, 1, journal) != 1) break;
            if (std::fread(page.data(), 1, page.size(), journal) != page.size()) break;
            std::fseek(file, (long)index * (long)head[1], SEEK_SET);
            std::fwrite(page.data(), 1, page.size(), file);
        }
        std::fclose(file);
    }
    std::fclose(journal);
    std::remove(journalName.c_str());
}

bool StorageFile::Open(const char* fileName, int pageSize) {
    Close();
    if (pageSize < 32) return false;
    ApplyJournal(fileName);
    file_ = std::fopen(fileName, "r+b");
    if (!file_) return false;
    fileName_ = fileName;
    pageSize_ = pageSize;
    state_ = STATE_OPEN;
    if (!BeginTransaction()) {
        Close();
        return false;
    }
    int32_t* header = GetPage(0);
    if (!header || (uint32_t)header[0] != kMagic || header[1] != pageSize_ ||
        FileLength(file_) / pageSize_ < header[2]) {
        Close();
        return false;
    }
    CancelTransaction();
    return true;
}

bool StorageFile::BeginTransaction() {
    CancelTransaction();
    if (state_ != STATE_OPEN) return false;
    if ((int)cache_.size() > kCachePages) cache_.clear();
    state_ = STATE_TRANSACTION;
    return true;
}

bool StorageFile::CancelTransaction() {
    if (state_ < STATE_TRANSACTION) return false;
    dirty_.clear();
    state_ = STATE_OPEN;
    return true;
}

bool StorageFile::CommitTransaction() {
    if (state_ != STATE_TRANSACTION) return false;
    if (!dirty_.empty()) {
        long fileSize = FileLength(file_);
        std::vector<std::pair<int, std::vector<int32_t>>> previous;
        for (auto& entry : dirty_) {
            if ((long)(entry.first + 1) * pageSize_ > fileSize) continue;
            std::vector<int32_t> page;
            if (!ReadPage(entry.first, page)) {
                Error();
                return false;
            }
            previous.push_back(std::make_pair(entry.first, std::move(page)));
        }
        std::string journalName = JournalPath(fileName_.c_str());
        if (!previous.empty()) {
            std::FILE* journal = std::fopen(journalName.c_str(), "wb");
            if (!journal) {
                Error();
                return false;
            }
            uint32_t head[3] = {kJournalMagic, (uint32_t)pageSize_, (uint32_t)previous.size()};
            bool ok = std::fwrite(head, 4, 3, journal) == 3;
            for (auto& p : previous) {
                ok = ok && std::fwrite(&p.first, 4, 1, journal) == 1;
                ok = ok && std::fwrite(p.second.data(), 1, (size_t)pageSize_, journal) ==
                                    (size_t)pageSize_;
            }
            ok = std::fflush(journal) == 0 && ok;
            std::fclose(journal);
            if (!ok) {
                std::remove(journalName.c_str());
                Error();
                return false;
            }
        }
        for (auto& entry : dirty_) {
            std::fseek(file_, (long)entry.first * pageSize_, SEEK_SET);
            if (std::fwrite(entry.second.data(), 1, (size_t)pageSize_, file_) !=
                (size_t)pageSize_) {
                Error();
                return false;
            }
            // keep written pages in read cache
            cache_[entry.first] = entry.second;
        }
        if (std::fflush(file_) != 0) {
            Error();
            return false;
        }
        std::remove(journalName.c_str());
        dirty_.clear();
    }
    state_ = STATE_OPEN;
    return true;
}

bool StorageFile::ReadPage(int index, std::vector<int32_t>& page) {
    page.assign((size_t)pageSize_ / 4, 0);
    if (!file_ || index < 0) return false;
    long offset = (long)index * pageSize_;
    if (offset + pageSize_ > FileLength(file_)) return true;  // new zero page
    std::fseek(file_, offset, SEEK_SET);
    return std::fread(page.data(), 1, (size_t)pageSize_, file_) == (size_t)pageSize_;
}

int32_t* StorageFile::GetPage(int index) {
    if (index < 0) return nullptr;
    auto dirty = dirty_.find(index);
    if (dirty != dirty_.end()) return dirty->second.data();
    auto cached = cache_.find(index);
    if (cached != cache_.end()) return cached->second.data();
    std::vector<int32_t> page;
    if (!ReadPage(index, page)) {
        Error();
        return nullptr;
    }
    return cache_.emplace(index, std::move(page)).first->second.data();
}

int32_t* StorageFile::SetPage(int index) {
    if (state_ != STATE_TRANSACTION || index < 0) return nullptr;
    auto dirty = dirty_.find(index);
    if (dirty != dirty_.end()) return dirty->second.data();
    int32_t* source = GetPage(index);
    if (!source) return nullptr;
    std::vector<int32_t> page(source, source + pageSize_ / 4);
    return dirty_.emplace(index, std::move(page)).first->second.data();
}

int StorageFile::GetNumPages() {
    int32_t* header = GetPage(0);
    return header ? header[2] : 0;
}

int StorageFile::GetFileSize() { return file_ ? (int)FileLength(file_) : 0; }

int StorageFile::NewPage() {
    int32_t* header = GetPage(0);
    if (!header) return -1;
    int freeList = header[3];
    if (freeList == -1) {
        int32_t* writable = SetPage(0);
        if (!writable) return -1;
        return writable[2]++;
    }
    int32_t* list = GetPage(freeList);
    if (!list) return -1;
    if (list[1] < 1) {
        int next = list[0];
        int32_t* writable = SetPage(0);
        if (!writable) return -1;
        writable[3] = next;
        return freeList;
    }
    int32_t* writable = SetPage(freeList);
    if (!writable) return -1;
    int count = --writable[1];
    int page = writable[2 + count];
    writable[2 + count] = 0;
    return page;
}

int StorageFile::ReleasePage(int index) {
    int32_t* header = GetPage(0);
    if (!header) return -1;
    if (index < header[5] / pageSize_) {
        Error();
        return -1;
    }
    int freeList = header[3];
    if (freeList != -1) {
        int32_t* list = GetPage(freeList);
        if (!list) return -1;
        if (list[1] < (pageSize_ - 8) / 4) {
            int32_t* writable = SetPage(freeList);
            if (!writable) return -1;
            writable[2 + writable[1]] = index;
            writable[1]++;
            return 0;
        }
    }
    int32_t* writableHeader = SetPage(0);
    int32_t* page = writableHeader ? SetPage(index) : nullptr;
    if (!page) return -1;
    writableHeader = SetPage(0);
    page[1] = 0;
    page[0] = writableHeader[3];
    writableHeader[3] = index;
    return 0;
}

bool StorageFile::GetHeaderObjectSize(int& size) {
    int32_t* header = GetPage(0);
    if (!header) return false;
    size = header[6];
    return true;
}

bool StorageFile::GetHeaderObject(void* data, int& size) {
    int32_t* header = GetPage(0);
    if (!header) return false;
    int objSize = header[6];
    if (objSize < 0) {
        Error();
        return false;
    }
    if (size < objSize) {
        size = objSize;
        return true;
    }
    size = objSize;
    if (objSize == 0) return true;
    // Header object lives in the tail of page 0 after the fixed header words.
    int avail = pageSize_ - kHeaderSize;
    unsigned char* out = (unsigned char*)data;
    int copy = objSize < avail ? objSize : avail;
    std::memcpy(out, (unsigned char*)header + kHeaderSize, (size_t)copy);
    return true;
}

bool StorageFile::SetHeaderObject(const void* data, int size) {
    if (state_ != STATE_TRANSACTION) return false;
    if (size < 0 || size > pageSize_ - kHeaderSize) return false;
    int32_t* header = SetPage(0);
    if (!header) return false;
    header[6] = size;
    if (size > 0)
        std::memcpy((unsigned char*)header + kHeaderSize, data, (size_t)size);
    return true;
}

bool StorageFile::FindElement(uint32_t key, int& value, bool& found) {
    found = false;
    value = -1;
    int32_t* header = GetPage(0);
    if (!header) return false;
    int root = header[4];
    if (root < 0) return true;
    int order = Order();
    int node = root;
    for (int depth = 0; depth < 64; ++depth) {
        int32_t* page = GetPage(node);
        if (!page) return false;
        if (page[0] == 1) {
            // leaf: keys at +2, values at +2+order
            const uint32_t* keys = (const uint32_t*)(page + 2);
            int count = page[1];
            for (int i = 0; i < count; ++i) {
                if (keys[i] == key) {
                    found = true;
                    value = page[2 + order + i];
                    return true;
                }
            }
            return true;
        }
        if (page[0] != 0) {
            Error();
            return false;
        }
        const uint32_t* keys = (const uint32_t*)(page + 2);
        int child = 0;
        while (child < page[1] && keys[child] <= key) ++child;
        node = page[2 + order + child];
        if (node < 0) {
            Error();
            return false;
        }
    }
    Error();
    return false;
}

bool StorageFile::SplitLeafAndInsert(int pageIndex, uint32_t key, int value, uint32_t& splitKey,
                                     int& newPage) {
    int order = Order();
    int32_t* page = GetPage(pageIndex);
    if (!page) return false;
    std::vector<uint32_t> keys(page + 2, page + 2 + order);
    std::vector<int32_t> values(page + 2 + order, page + 2 + 2 * order);
    int next = page[2 + 2 * order];
    size_t pos = 0;
    while (pos < keys.size() && keys[pos] < key) ++pos;
    keys.insert(keys.begin() + (std::ptrdiff_t)pos, key);
    values.insert(values.begin() + (std::ptrdiff_t)pos, value);
    newPage = NewPage();
    if (newPage < 0) return false;
    int leftCount = (order + 1) / 2;
    int rightCount = order + 1 - leftCount;
    int32_t* right = SetPage(newPage);
    int32_t* left = right ? SetPage(pageIndex) : nullptr;
    if (!left) return false;
    right = SetPage(newPage);
    std::memset(right, 0, (size_t)pageSize_);
    right[0] = 1;
    right[1] = rightCount;
    for (int i = 0; i < rightCount; ++i) {
        right[2 + i] = (int32_t)keys[(size_t)leftCount + (size_t)i];
        right[2 + order + i] = values[(size_t)leftCount + (size_t)i];
    }
    right[2 + 2 * order] = next;
    left[1] = leftCount;
    for (int i = 0; i < order; ++i) {
        left[2 + i] = i < leftCount ? (int32_t)keys[(size_t)i] : 0;
        left[2 + order + i] = i < leftCount ? values[(size_t)i] : 0;
    }
    left[2 + 2 * order] = newPage;
    splitKey = keys[(size_t)leftCount];
    return true;
}

bool StorageFile::SplitNodeAndInsert(int pageIndex, uint32_t key, int child, uint32_t& splitKey,
                                     int& newPage) {
    int order = Order();
    int32_t* page = GetPage(pageIndex);
    if (!page) return false;
    std::vector<uint32_t> keys(page + 2, page + 2 + order);
    std::vector<int32_t> children(page + 2 + order, page + 2 + order + order + 1);
    size_t pos = 0;
    while (pos < keys.size() && keys[pos] <= key) ++pos;
    keys.insert(keys.begin() + (std::ptrdiff_t)pos, key);
    children.insert(children.begin() + (std::ptrdiff_t)pos + 1, child);
    newPage = NewPage();
    if (newPage < 0) return false;
    int leftCount = (order + 1) / 2;
    int rightCount = order - leftCount;
    int32_t* right = SetPage(newPage);
    int32_t* left = right ? SetPage(pageIndex) : nullptr;
    if (!left) return false;
    right = SetPage(newPage);
    std::memset(right, 0, (size_t)pageSize_);
    right[0] = 0;
    right[1] = rightCount;
    for (int i = 0; i < rightCount; ++i)
        right[2 + i] = (int32_t)keys[(size_t)leftCount + 1 + (size_t)i];
    for (int i = 0; i <= rightCount; ++i)
        right[2 + order + i] = children[(size_t)leftCount + 1 + (size_t)i];
    left[1] = leftCount;
    for (int i = 0; i < order; ++i)
        left[2 + i] = i < leftCount ? (int32_t)keys[(size_t)i] : 0;
    for (int i = 0; i <= order; ++i)
        left[2 + order + i] = i <= leftCount ? children[(size_t)i] : 0;
    splitKey = keys[(size_t)leftCount];
    return true;
}

bool StorageFile::InsertElement(uint32_t key, int value) {
    if (state_ != STATE_TRANSACTION) return false;
    int order = Order();
    int32_t* header = GetPage(0);
    if (!header) return false;
    int root = header[4];
    if (root < 0) {
        int leaf = NewPage();
        if (leaf < 0) return false;
        int32_t* page = SetPage(leaf);
        int32_t* writableHeader = page ? SetPage(0) : nullptr;
        if (!writableHeader) return false;
        page = SetPage(leaf);
        std::memset(page, 0, (size_t)pageSize_);
        page[0] = 1;
        page[1] = 1;
        page[2] = (int32_t)key;
        page[2 + order] = value;
        page[2 + 2 * order] = -1;
        writableHeader[4] = leaf;
        return true;
    }

    std::vector<int> path;
    int node = root;
    for (;;) {
        int32_t* page = GetPage(node);
        if (!page) return false;
        path.push_back(node);
        if (page[0] == 1) break;
        if (page[0] != 0 || path.size() > 64) {
            Error();
            return false;
        }
        const uint32_t* keys = (const uint32_t*)(page + 2);
        int child = 0;
        while (child < page[1] && keys[child] <= key) ++child;
        node = page[2 + order + child];
        if (node < 0) {
            Error();
            return false;
        }
    }

    int32_t* leaf = GetPage(node);
    int count = leaf[1];
    int pos = 0;
    while (pos < count && (uint32_t)leaf[2 + pos] < key) ++pos;
    if (pos < count && (uint32_t)leaf[2 + pos] == key) {
        if (leaf[2 + order + pos] == value) return true;
        leaf = SetPage(node);
        if (!leaf) return false;
        leaf[2 + order + pos] = value;
        return true;
    }
    if (count < order) {
        leaf = SetPage(node);
        if (!leaf) return false;
        std::memmove(leaf + 3 + pos, leaf + 2 + pos, (size_t)(count - pos) * 4);
        std::memmove(leaf + 3 + order + pos, leaf + 2 + order + pos, (size_t)(count - pos) * 4);
        leaf[2 + pos] = (int32_t)key;
        leaf[2 + order + pos] = value;
        leaf[1] = count + 1;
        return true;
    }

    uint32_t splitKey = 0;
    int newPage = -1;
    if (!SplitLeafAndInsert(node, key, value, splitKey, newPage)) return false;
    path.pop_back();
    while (!path.empty()) {
        int parent = path.back();
        path.pop_back();
        int32_t* page = GetPage(parent);
        if (!page) return false;
        int n = page[1];
        if (n < order) {
            page = SetPage(parent);
            if (!page) return false;
            int at = 0;
            while (at < n && (uint32_t)page[2 + at] <= splitKey) ++at;
            std::memmove(page + 3 + at, page + 2 + at, (size_t)(n - at) * 4);
            std::memmove(page + 2 + order + at + 2, page + 2 + order + at + 1,
                         (size_t)(n - at) * 4);
            page[2 + at] = (int32_t)splitKey;
            page[2 + order + at + 1] = newPage;
            page[1] = n + 1;
            return true;
        }
        uint32_t upKey = 0;
        int upPage = -1;
        if (!SplitNodeAndInsert(parent, splitKey, newPage, upKey, upPage)) return false;
        splitKey = upKey;
        newPage = upPage;
    }

    int newRoot = NewPage();
    int32_t* page = newRoot >= 0 ? SetPage(newRoot) : nullptr;
    int32_t* writableHeader = page ? SetPage(0) : nullptr;
    if (!writableHeader) return false;
    page = SetPage(newRoot);
    int oldRoot = writableHeader[4];
    std::memset(page, 0, (size_t)pageSize_);
    page[0] = 0;
    page[1] = 1;
    page[2] = (int32_t)splitKey;
    page[2 + order] = oldRoot;
    page[2 + order + 1] = newPage;
    writableHeader[4] = newRoot;
    return true;
}

bool StorageFile::GetObjectSize(uint32_t key, int& size) {
    int value = -1;
    bool found = false;
    if (!FindElement(key, value, found)) return false;
    if (!found || value == -1) {
        size = 0;
        return true;
    }
    int32_t* page = GetPage(value);
    if (!page) return false;
    size = page[1];
    return true;
}

bool StorageFile::ObjectExists(uint32_t key, bool& exists) {
    int value = -1;
    bool found = false;
    if (!FindElement(key, value, found)) return false;
    exists = found && value != -1;
    return true;
}

bool StorageFile::ReadObject(uint32_t key, void* data, int& size) {
    int value = -1;
    bool found = false;
    if (!FindElement(key, value, found)) return false;
    if (!found || value == -1) {
        size = 0;
        return true;
    }
    int32_t* page = GetPage(value);
    if (!page) return false;
    int remaining = page[1];
    if (remaining > size) {
        size = 0;
        return true;
    }
    if (remaining < 0) {
        Error();
        return false;
    }
    size = remaining;
    unsigned char* out = (unsigned char*)data;
    int perPage = pageSize_ - 8;
    while (page[1] == remaining) {
        int n = remaining < perPage ? remaining : perPage;
        std::memcpy(out, page + 2, (size_t)n);
        out += n;
        remaining -= n;
        if (remaining == 0) return true;
        if (page[0] == -1) break;
        page = GetPage(page[0]);
        if (!page) return false;
    }
    Error();
    return false;
}

bool StorageFile::WriteObject(uint32_t key, const void* data, int size) {
    if (state_ != STATE_TRANSACTION) return false;
    int value = -1;
    bool found = false;
    if (!FindElement(key, value, found)) return false;
    int32_t* page;
    if (!found || value == -1) {
        value = NewPage();
        if (value == -1) return false;
        if (!InsertElement(key, value)) return false;
        page = SetPage(value);
        if (!page) return false;
        page[0] = -1;
    } else {
        page = SetPage(value);
        if (!page) return false;
    }
    const unsigned char* in = (const unsigned char*)data;
    int perPage = pageSize_ - 8;
    int remaining = size;
    for (;;) {
        int n = remaining < perPage ? remaining : perPage;
        page[1] = remaining;
        std::memcpy(page + 2, in, (size_t)n);
        std::memset((unsigned char*)(page + 2) + n, 0, (size_t)(perPage - n));
        in += n;
        remaining -= n;
        int next = page[0];
        if (remaining == 0) {
            page[0] = -1;
            while (next != -1) {
                int32_t* old = GetPage(next);
                if (!old) return false;
                int following = old[0];
                if (ReleasePage(next) == -1) return false;
                next = following;
            }
            return true;
        }
        if (next == -1) {
            next = NewPage();
            if (next == -1) return false;
            page[0] = next;
            page = SetPage(next);
            if (!page) return false;
            page[0] = -1;
        } else {
            page = SetPage(next);
            if (!page) return false;
        }
    }
}

bool StorageFile::DeleteObject(uint32_t key) {
    if (state_ != STATE_TRANSACTION) return false;
    int value = -1;
    bool found = false;
    if (!FindElement(key, value, found)) return false;
    if (!found || value == -1) return true;
    if (!InsertElement(key, -1)) return false;
    while (value != -1) {
        int32_t* page = GetPage(value);
        if (!page) return false;
        int next = page[0];
        if (ReleasePage(value) == -1) return false;
        value = next;
    }
    return true;
}
