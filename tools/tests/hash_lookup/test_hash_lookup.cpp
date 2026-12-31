// Host-side test for src/features/cpu_optimizations/hash_lookup/index.cpp.
//
// The index is driven against a synthetic engine image with the real list-head
// RVAs and real node layouts. No server, no Wine. The assembly stubs cannot run
// here (they are engine-side entry points), but every index decision they rely
// on is exercised: prepend-only sync, newest-first duplicate resolution,
// command invalidation, alias case folding, the matrix/timescale quirk,
// sofplus `~` temporaries, non-ASCII fallback, and table growth.

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "log.h"

// ---- synthetic engine image -----------------------------------------------
namespace fake {

constexpr unsigned kImageSize = 0x800000;

char* image = nullptr;

void Init() {
    image = static_cast<char*>(std::calloc(1, kImageSize));
    if (!image) {
        std::printf("calloc failed\n");
        std::exit(2);
    }
}

void*& Head(unsigned rva) {
    return *reinterpret_cast<void**>(image + rva);
}

}  // namespace fake

// ---- node layouts (retail SoF) --------------------------------------------
struct CvarNode {
    const char* name;
    const char* string;
    const char* latched;
    int flags;
    int unknown;
    int modified;
    float value;
    CvarNode* next;
};
static_assert(sizeof(CvarNode) == 0x20, "cvar_t layout");

struct CmdNode {
    CmdNode* next;
    const char* name;
    void* function;
};
static_assert(sizeof(CmdNode) == 0x0C, "cmd_function_t layout");

struct AliasNode {
    AliasNode* next;
    char name[32];
    char* value;
};
static_assert(sizeof(AliasNode) == 0x28, "cmdalias_t layout");

extern "C" void PrintOutImpl(int, const char* msg, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, msg);
    vsnprintf(buf, sizeof(buf), msg, ap);
    va_end(ap);
    std::printf("  log: %s", buf);
}

#include "../../../src/features/cpu_optimizations/hash_lookup/index.cpp"

namespace {

int g_failures = 0;

#define CHECK(cond, ...) do { if (!(cond)) { ++g_failures; \
    std::printf("  FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); \
    std::printf("\n"); } } while (0)

CvarNode* MakeCvar(const char* name, CvarNode* next) {
    auto* n = new CvarNode{};
    n->name = strdup(name);
    n->string = "";
    n->value = 1.0f;
    n->next = next;
    return n;
}

CmdNode* MakeCmd(const char* name, CmdNode* next) {
    auto* n = new CmdNode{};
    n->name = strdup(name);
    n->next = next;
    return n;
}

AliasNode* MakeAlias(const char* name, AliasNode* next) {
    auto* n = new AliasNode{};
    std::snprintf(n->name, sizeof(n->name), "%s", name);
    n->next = next;
    n->value = const_cast<char*>("");
    return n;
}

void SetCmdArgv(const char* word) {
    // cmd_argv is the array itself at the RVA, not a pointer to an array.
    *reinterpret_cast<char**>(fake::image + hashlookup::kRvaCmdArgv) =
        const_cast<char*>(word);
}

int FindExec(const char* word) {
    SetCmdArgv(word);
    return HashLookup_FindExec();
}

const char* CmdNameOf(void* n) { return static_cast<CmdNode*>(n)->name; }
const char* AliasNameOf(void* n) { return static_cast<AliasNode*>(n)->name; }

void ResetLists() {
    fake::Head(hashlookup::kRvaCvarVars) = nullptr;
    fake::Head(hashlookup::kRvaCmdFunctions) = nullptr;
    fake::Head(hashlookup::kRvaCmdAlias) = nullptr;
    hashlookup::IndexReset();
    hashlookup::IndexBind(reinterpret_cast<unsigned char*>(fake::image));
}

void Test_EmptyAndBasicCvars() {
    ResetLists();
    CHECK(HashLookup_FindCvar("nope") == nullptr, "empty cvar list returned a node");

    CvarNode* a = MakeCvar("alpha", nullptr);
    CvarNode* b = MakeCvar("beta", a);
    fake::Head(hashlookup::kRvaCvarVars) = b;
    CHECK(HashLookup_FindCvar("alpha") == a, "alpha not found");
    CHECK(HashLookup_FindCvar("beta") == b, "beta not found");
    CHECK(HashLookup_FindCvar("Alpha") == nullptr, "cvar lookup folded case");

    // Prepend a node after the first sync; only the new prefix is walked.
    CvarNode* g = MakeCvar("gamma", b);
    fake::Head(hashlookup::kRvaCvarVars) = g;
    CHECK(HashLookup_FindCvar("gamma") == g, "prepended cvar not indexed");
    CHECK(HashLookup_FindCvar("alpha") == a, "old cvar lost after prepend");
}

void Test_MatrixQuirkAndOrdering() {
    ResetLists();
    CvarNode* matrix = MakeCvar("matrix", nullptr);
    CvarNode* timescale = MakeCvar("timescale", matrix);
    fake::Head(hashlookup::kRvaCvarVars) = timescale;
    // timescale is nearer the head, so Cvar_FindVar("matrix") returns it.
    CHECK(HashLookup_FindCvar("matrix") == timescale, "matrix quirk did not prefer head timescale");
    CHECK(HashLookup_FindCvar("timescale") == timescale, "timescale lookup wrong");

    CvarNode* matrixHead = MakeCvar("matrix", timescale);
    fake::Head(hashlookup::kRvaCvarVars) = matrixHead;
    CHECK(HashLookup_FindCvar("matrix") == matrixHead, "matrix quirk did not prefer head matrix");
    CHECK(HashLookup_FindCvar("Matrix") == nullptr, "matrix quirk folded case");
}

void Test_CommandsAndAliases() {
    ResetLists();
    CmdNode* fooOld = MakeCmd("Foo", nullptr);
    CmdNode* fooNew = MakeCmd("foo", fooOld);
    AliasNode* alias = MakeAlias("Alias", nullptr);
    fake::Head(hashlookup::kRvaCmdFunctions) = fooNew;
    fake::Head(hashlookup::kRvaCmdAlias) = alias;

    CHECK(FindExec("foo") == 1 && HashLookup_ExecNode == fooNew,
          "newest command duplicate did not win");
    CHECK(FindExec("FOO") == 1 && HashLookup_ExecNode == fooNew,
          "command lookup is not case-insensitive");
    CHECK(FindExec("alias") == 2 && HashLookup_ExecNode == alias,
          "alias lookup failed");
    CHECK(FindExec("nope") == 0 && HashLookup_ExecNode == nullptr,
          "unknown command did not fall through");

    // Cmd_RemoveCommand unlinks the newest duplicate and invalidates the index.
    fake::Head(hashlookup::kRvaCmdFunctions) = fooOld;
    HashLookup_InvalidateCommands();
    CHECK(FindExec("foo") == 1 && HashLookup_ExecNode == fooOld,
          "older duplicate not visible after removal");
    CHECK(HashLookup_FindCvar("foo") == nullptr,
          "command name leaked into the cvar index");

    // Cmd_Alias_f rewrites the inline name in place for a case-different
    // reuse. The folded key and hash must still match.
    std::snprintf(alias->name, sizeof(alias->name), "%s", "ALIAS");
    CHECK(FindExec("alias") == 2 && HashLookup_ExecNode == alias,
          "alias key went stale after in-place case rewrite");
}

void Test_TildeTemporariesAreNotIndexed() {
    ResetLists();
    CvarNode* permanent = MakeCvar("permanent", nullptr);
    CvarNode* temp = MakeCvar("~tmp", permanent);
    fake::Head(hashlookup::kRvaCvarVars) = temp;
    CHECK(HashLookup_FindCvar("~tmp") == temp, "tilde temporary not found by linear walk");
    CHECK(HashLookup_FindCvar("permanent") == permanent, "permanent cvar not found");

    // sofplus frees the temporary and splices the head back; the anchor must
    // not point at the freed node.
    fake::Head(hashlookup::kRvaCvarVars) = permanent;
    CHECK(HashLookup_FindCvar("~tmp") == nullptr, "unlinked temporary still visible");
    CvarNode* next = MakeCvar("next", permanent);
    fake::Head(hashlookup::kRvaCvarVars) = next;
    CHECK(HashLookup_FindCvar("next") == next, "new cvar after temporary removal not indexed");
    CHECK(HashLookup_FindCvar("permanent") == permanent, "permanent lost after temporary removal");
}

void Test_TildeHeadAddressReuseSyncs() {
    ResetLists();
    CvarNode* permanent = MakeCvar("permanent", nullptr);
    CvarNode* temp = MakeCvar("~tmp", permanent);
    fake::Head(hashlookup::kRvaCvarVars) = temp;
    CHECK(HashLookup_FindCvar("permanent") == permanent, "permanent baseline missing");

    // sofplus frees the temporary and a permanent cvar is allocated at the
    // exact same address; the raw head pointer value is unchanged. The cache
    // must not skip Sync() just because the address matches the freed ~node.
    const char* freshName = strdup("fresh");
    temp->name = freshName;
    temp->string = "";
    temp->latched = nullptr;
    temp->next = permanent;
    fake::Head(hashlookup::kRvaCvarVars) = temp;
    CHECK(HashLookup_FindCvar("fresh") == temp,
          "permanent cvar reusing a ~head address was not indexed");
    CHECK(HashLookup_FindCvar("permanent") == permanent,
          "permanent anchor lost after ~head address reuse");
}

void Test_NonAsciiFallsBack() {
    ResetLists();
    CvarNode* high = MakeCvar("caf\xC4", nullptr);
    CvarNode* ascii = MakeCvar("cafe", high);
    fake::Head(hashlookup::kRvaCvarVars) = ascii;
    CHECK(HashLookup_FindCvar("cafe") == ascii, "ASCII cvar not found");
    CHECK(HashLookup_FindCvar("caf\xC4") == high, "high-byte cvar did not take linear path");
    CHECK(HashLookup_FindCvar("caf") == nullptr, "ASCII prefix matched a high-byte key");
}

void Test_TableGrowth() {
    ResetLists();
    constexpr int kCount = 1800;
    std::vector<CvarNode*> nodes;
    nodes.reserve(kCount);
    CvarNode* head = nullptr;
    for (int i = 0; i < kCount; ++i) {
        char name[32];
        std::snprintf(name, sizeof(name), "cvar_%04d", i);
        head = MakeCvar(name, head);
        nodes.push_back(head);
    }
    fake::Head(hashlookup::kRvaCvarVars) = head;
    CHECK(HashLookup_FindCvar("cvar_1799") == nodes.back(), "first inserted (head) not found");
    CHECK(HashLookup_FindCvar("cvar_0000") == nodes.front(), "last inserted (tail) not found");
    CHECK(HashLookup_FindCvar("cvar_0900") == nodes[900], "middle cvar not found after growth");
    CHECK(HashLookup_FindCvar("cvar_9999") == nullptr, "absent cvar found after growth");
}

}  // namespace

int main() {
    fake::Init();
    Test_EmptyAndBasicCvars();
    Test_MatrixQuirkAndOrdering();
    Test_CommandsAndAliases();
    Test_TildeTemporariesAreNotIndexed();
    Test_TildeHeadAddressReuseSyncs();
    Test_NonAsciiFallsBack();
    Test_TableGrowth();
    hashlookup::IndexReset();

    if (g_failures == 0)
        std::printf("\nAll hash_lookup tests passed.\n");
    else
        std::printf("\n%d failure(s).\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
