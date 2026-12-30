// TreeSitter for y--: Language, Parser, Tree, Node, TreeCursor and Query over the tree-sitter C library.
// Lifetimes: a Parser, Tree and Query keep their Language (and so the loaded grammar) alive; a Node and a TreeCursor
// keep their Tree alive; a Capture and a Match keep theirs. close() on an object drops the object's own handle only.
#include "ymmlib.hpp"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <set>
#include <sstream>
#include <tree_sitter/api.h>
#if defined(_WIN32)
// declared as library_host.hpp does: windows.h would bring macros that clash with names of y--
struct HINSTANCE__;
extern "C" {
__declspec(dllimport) HINSTANCE__ *__stdcall LoadLibraryW(const wchar_t *);
__declspec(dllimport) int __stdcall FreeLibrary(HINSTANCE__ *);
__declspec(dllimport) intptr_t(__stdcall *__stdcall GetProcAddress(HINSTANCE__ *, const char *))();
__declspec(dllimport) unsigned long __stdcall GetLastError();
}
static void *dlopen(const char *file, int) { return LoadLibraryW(std::filesystem::u8path(file).c_str()); }
static void *dlsym(void *h, const char *name) { return reinterpret_cast<void *>(GetProcAddress(static_cast<HINSTANCE__ *>(h), name)); }
static int dlclose(void *h) { return !FreeLibrary(static_cast<HINSTANCE__ *>(h)); }
static const char *dlerror() {
	static thread_local std::string e;
	e = "Windows error " + std::to_string(GetLastError());
	return e.c_str();
}
#define RTLD_NOW 0
#define RTLD_LOCAL 0
#else
#include <dlfcn.h>
#endif
#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>
using namespace ymmlib;

namespace {

#if defined(_WIN32)
const char *LIBEXT = ".dll";
#elif defined(__APPLE__)
const char *LIBEXT = ".dylib";
#else
const char *LIBEXT = ".so";
#endif
const size_t MAX_TEXT = 0x7fffffffu; // tree-sitter offsets are 32 bit

struct LangH {
	void *dl = nullptr;
	const TSLanguage *lang = nullptr;
	std::string name;
	~LangH() {
		if (dl)
			dlclose(dl);
	}
};
using LangP = std::shared_ptr<LangH>;

struct TreeH {
	TSTree *tree = nullptr;
	LangP lang;
	std::string src;
	std::vector<std::pair<uint32_t, uint32_t>> changed;
	~TreeH() {
		if (tree)
			ts_tree_delete(tree);
	}
};
using TreeP = std::shared_ptr<TreeH>;

struct ParserH {
	TSParser *p = nullptr;
	LangP lang;
	~ParserH() {
		if (p)
			ts_parser_delete(p);
	}
};
struct NodeH {
	TSNode n;
	TreeP t;
};
struct CursorH {
	TSTreeCursor c;
	TreeP t;
	CursorH(TSNode n, TreeP tr) : c(ts_tree_cursor_new(n)), t(std::move(tr)) {}
	~CursorH() { ts_tree_cursor_delete(&c); }
};

struct Pred {
	enum Kind { EQ, MATCH, ANY_OF } kind = EQ;
	bool negate = false, any = false;
	uint32_t cap = 0;
	bool bIsCap = false;
	uint32_t bCap = 0;
	std::string bStr;
	std::vector<std::string> set;
	pcre2_code *re = nullptr;
};
struct QueryH {
	TSQuery *q = nullptr;
	LangP lang;
	std::vector<std::string> names;
	std::vector<std::vector<Pred>> preds; // by pattern
	~QueryH() {
		if (q)
			ts_query_delete(q);
		for (auto &v : preds)
			for (auto &p : v)
				if (p.re)
					pcre2_code_free(p.re);
	}
};
using QueryP = std::shared_ptr<QueryH>;

struct CapH {
	std::string name;
	uint32_t index;
	TSNode n;
	TreeP t;
};
struct MatchH {
	uint32_t pattern;
	std::vector<CapH> caps;
	QueryP q;
};

Class *gLang, *gTree, *gNode, *gCursor, *gCap, *gMatch;

template <class T> T &ref(Args &a) { return **a.handle<std::shared_ptr<T>>(); }
template <class T> T &refArg(Args &a, size_t i, Class &c) { return **a.handle<std::shared_ptr<T>>(i, c); }
template <class T> void dropRef(void *p) { delete static_cast<std::shared_ptr<T> *>(p); }
template <class T> void *newRef(std::shared_ptr<T> p) { return new std::shared_ptr<T>(std::move(p)); }

Value nodeValue(const TreeP &t, TSNode n) {
	if (ts_node_is_null(n))
		return Value::None();
	return gNode->make(new NodeH{n, t});
}
Value nodeList(const TreeP &t, const std::vector<TSNode> &v) {
	std::vector<Value> out;
	out.reserve(v.size());
	for (const auto &n : v)
		out.push_back(nodeValue(t, n));
	return Value::List(out);
}
NodeH &nodeOf(Args &a) { return *a.handle<NodeH>(); }
Value str(const char *s) { return s ? Value::String(s) : Value::None(); }
Value langValue(const LangP &l) { return gLang->make(newRef(l)); }

// row and (byte) column of a byte offset
std::pair<uint32_t, uint32_t> pointOf(const std::string &s, size_t off) {
	uint32_t row = 0;
	size_t ls = 0;
	for (size_t i = 0; i < off && i < s.size(); i++)
		if (s[i] == '\n') {
			row++;
			ls = i + 1;
		}
	return {row, (uint32_t)(off - ls)};
}
bool isCont(const std::string &s, size_t i) { return i < s.size() && ((unsigned char)s[i] & 0xC0) == 0x80; }
size_t checkByte(const TreeH &t, long long b, const char *what, const std::string &fn, int l, int c) {
	if (b < 0 || (unsigned long long)b > t.src.size())
		throw IndexError(fn + ": " + what + " " + std::to_string(b) + " is outside 0.." + std::to_string(t.src.size()), l, c);
	return (size_t)b;
}
void checkSize(const std::string &s, const std::string &fn, int l, int c) {
	if (s.size() > MAX_TEXT)
		throw ValueError(fn + ": the text is longer than 2 GiB, which tree-sitter cannot address", l, c);
}

// ---- Language ----

std::string baseName(const std::string &path) {
	std::string f = std::filesystem::path(path).filename().string();
	size_t dot = f.find('.');
	if (dot != std::string::npos)
		f.erase(dot);
	if (f.rfind("libtree-sitter-", 0) == 0)
		f.erase(0, 15);
	else if (f.rfind("tree-sitter-", 0) == 0)
		f.erase(0, 12);
	else if (f.rfind("lib", 0) == 0)
		f.erase(0, 3);
	return f;
}

LangP loadLanguage(const std::string &source, const std::string &grammar, const std::string &fn, int l, int c) {
#if defined(_WIN32)
	bool isPath = source.find_first_of("/\\") != std::string::npos || source.find(LIBEXT) != std::string::npos;
#else
	bool isPath = source.find('/') != std::string::npos || source.find(LIBEXT) != std::string::npos;
#endif
	std::string file = isPath ? source : std::string("libtree-sitter-") + source + LIBEXT;
	std::string name = !grammar.empty() ? grammar : isPath ? baseName(source) : source;
	if (isPath && !std::filesystem::exists(source))
		throw FileNotFoundError(fn + ": no grammar file '" + source + "'", l, c);
	if (name.empty())
		throw ValueError(fn + ": the grammar name is empty", l, c);
	for (char ch : name)
		if (!isalnum((unsigned char)ch) && ch != '_' && ch != '-')
			throw ValueError(fn + ": '" + name + "' is not a grammar name (letters, digits, '_' and '-')", l, c);
	void *dl = dlopen(file.c_str(), RTLD_NOW | RTLD_LOCAL);
	if (!dl) {
		const char *e = dlerror();
		if (isPath)
			throw ValueError(fn + ": cannot load '" + source + "': " + (e ? e : "unknown error"), l, c);
		throw FileNotFoundError(fn + ": no installed grammar '" + source + "' (looked for " + file + " in the library search path; Language.available() lists the installed ones, or pass the path of a grammar library)", l, c);
	}
	std::string sym = "tree_sitter_" + name;
	for (char &ch : sym)
		if (ch == '-')
			ch = '_';
	void *fp = dlsym(dl, sym.c_str());
	if (!fp) {
		dlclose(dl);
		throw ValueError(fn + ": '" + file + "' has no symbol " + sym + " (pass the grammar name as the second argument if the file is named differently)", l, c);
	}
	auto *lang = reinterpret_cast<const TSLanguage *(*)()>(fp)();
	if (!lang) {
		dlclose(dl);
		throw ValueError(fn + ": " + sym + " returned no language", l, c);
	}
	uint32_t v = ts_language_abi_version(lang);
	if (v < TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION || v > TREE_SITTER_LANGUAGE_VERSION) {
		dlclose(dl);
		throw ValueError(fn + ": the grammar '" + name + "' has ABI version " + std::to_string(v) + ", this tree-sitter supports " + std::to_string(TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION) + " to " + std::to_string(TREE_SITTER_LANGUAGE_VERSION), l, c);
	}
	auto h = std::make_shared<LangH>();
	h->dl = dl;
	h->lang = lang;
	h->name = name;
	return h;
}

std::vector<std::string> availableGrammars() {
	std::set<std::string> found;
#if defined(_WIN32)
	std::vector<std::string> dirs{"."}; // what LoadLibrary searches: the working folder and PATH
	const char *path = std::getenv("PATH");
	for (std::stringstream in(path ? path : ""); in;) {
		std::string d;
		if (std::getline(in, d, ';') && !d.empty())
			dirs.push_back(d);
	}
#else
	const char *dirs[] = {"/usr/lib", "/usr/lib64", "/usr/local/lib", "/usr/lib/x86_64-linux-gnu", "/usr/lib/aarch64-linux-gnu", "/opt/homebrew/lib", "/usr/local/opt/tree-sitter/lib"};
#endif
	std::string ext = LIBEXT;
	for (const auto &d : dirs) {
		std::error_code ec;
		for (std::filesystem::directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec)) {
			std::string f = it->path().filename().string();
			const std::string pre = "libtree-sitter-";
			if (f.size() > pre.size() + ext.size() && f.rfind(pre, 0) == 0 && f.compare(f.size() - ext.size(), ext.size(), ext) == 0)
				found.insert(f.substr(pre.size(), f.size() - pre.size() - ext.size()));
		}
	}
	return std::vector<std::string>(found.begin(), found.end());
}

// ---- Tree ----

Value makeTree(TSTree *t, const LangP &lang, std::string src) {
	auto th = std::make_shared<TreeH>();
	th->tree = t;
	th->lang = lang;
	th->src = std::move(src);
	return gTree->make(newRef(th));
}

TSParser *newParser(const LangP &lang, int l = 0, int c = 0) {
	TSParser *p = ts_parser_new();
	if (!ts_parser_set_language(p, lang->lang)) {
		ts_parser_delete(p);
		throw ValueError("TreeSitter: the parser rejected the language (ABI mismatch)", l, c);
	}
	return p;
}

std::string sliceChecked(const TreeH &t, size_t s, size_t e, const std::string &fn, int l, int c) {
	if (s > e)
		throw ValueError(fn + ": start " + std::to_string(s) + " is after end " + std::to_string(e), l, c);
	if (isCont(t.src, s) || isCont(t.src, e))
		throw ValueError(fn + ": byte offset " + std::to_string(isCont(t.src, s) ? s : e) + " is inside a multi-byte character", l, c);
	return t.src.substr(s, e - s);
}

// ---- Query ----

[[noreturn]] void queryFail(const std::string &src, uint32_t off, TSQueryError err, const std::string &fn, int l, int c) {
	auto pt = pointOf(src, off);
	size_t ls = src.rfind('\n', off ? off - 1 : 0);
	ls = (ls == std::string::npos || off == 0) ? 0 : ls + 1;
	size_t le = src.find('\n', off);
	std::string line = src.substr(ls, (le == std::string::npos ? src.size() : le) - ls);
	const char *kind = "error";
	switch (err) {
	case TSQueryErrorSyntax: kind = "syntax error"; break;
	case TSQueryErrorNodeType: kind = "unknown node type"; break;
	case TSQueryErrorField: kind = "unknown field name"; break;
	case TSQueryErrorCapture: kind = "invalid capture name"; break;
	case TSQueryErrorStructure: kind = "impossible pattern"; break;
	case TSQueryErrorLanguage: kind = "language mismatch"; break;
	default: break;
	}
	throw ValueError(fn + ": " + kind + " at line " + std::to_string(pt.first + 1) + ", column " + std::to_string(pt.second + 1) + ": " + line, l, c);
}

void buildPredicates(QueryH &q, const std::string &src, const std::string &fn, int l, int c) {
	uint32_t pc = ts_query_pattern_count(q.q);
	q.preds.resize(pc);
	for (uint32_t p = 0; p < pc; p++) {
		uint32_t n = 0;
		const TSQueryPredicateStep *steps = ts_query_predicates_for_pattern(q.q, p, &n);
		uint32_t i = 0;
		while (i < n) {
			uint32_t j = i;
			while (j < n && steps[j].type != TSQueryPredicateStepTypeDone)
				j++;
			std::vector<TSQueryPredicateStep> st(steps + i, steps + j);
			i = j + 1;
			if (st.empty())
				continue;
			auto strOf = [&](const TSQueryPredicateStep &s) {
				uint32_t len;
				const char *v = ts_query_string_value_for_id(q.q, s.value_id, &len);
				return std::string(v, len);
			};
			if (st[0].type != TSQueryPredicateStepTypeString)
				continue;
			std::string name = strOf(st[0]);
			if (!name.empty() && name.back() == '!')
				continue; // directives (#set!, #offset!) have no effect on matching
			auto where = [&]() {
				auto pt = pointOf(src, ts_query_start_byte_for_pattern(q.q, p));
				return " (pattern starting at line " + std::to_string(pt.first + 1) + ")";
			};
			Pred pr;
			bool ok = true;
			if (name == "eq?" || name == "not-eq?" || name == "any-eq?" || name == "any-not-eq?")
				pr.kind = Pred::EQ;
			else if (name == "match?" || name == "not-match?" || name == "any-match?" || name == "any-not-match?")
				pr.kind = Pred::MATCH;
			else if (name == "any-of?" || name == "not-any-of?")
				pr.kind = Pred::ANY_OF;
			else
				ok = false;
			pr.any = name.rfind("any-", 0) == 0 && pr.kind != Pred::ANY_OF;
			pr.negate = name.find("not-") != std::string::npos;
			if (!ok)
				throw ValueError(fn + ": unsupported predicate #" + name + where() + " (supported: #eq? #match? #any-of? with not- and any- forms)", l, c);
			if (st.size() < 3 || st[1].type != TSQueryPredicateStepTypeCapture)
				throw ValueError(fn + ": #" + name + " needs a capture and a value" + where(), l, c);
			pr.cap = st[1].value_id;
			if (pr.kind == Pred::ANY_OF) {
				for (size_t k = 2; k < st.size(); k++) {
					if (st[k].type != TSQueryPredicateStepTypeString)
						throw ValueError(fn + ": #" + name + " takes strings after the capture" + where(), l, c);
					pr.set.push_back(strOf(st[k]));
				}
			} else {
				if (st.size() != 3)
					throw ValueError(fn + ": #" + name + " takes a capture and one value" + where(), l, c);
				if (st[2].type == TSQueryPredicateStepTypeCapture) {
					pr.bIsCap = true;
					pr.bCap = st[2].value_id;
				} else
					pr.bStr = strOf(st[2]);
				if (pr.kind == Pred::MATCH) {
					if (pr.bIsCap)
						throw ValueError(fn + ": #" + name + " needs a string pattern" + where(), l, c);
					int ec;
					PCRE2_SIZE eo;
					pr.re = pcre2_compile((PCRE2_SPTR)pr.bStr.data(), pr.bStr.size(), PCRE2_UTF | PCRE2_MATCH_INVALID_UTF, &ec, &eo, nullptr);
					if (!pr.re) {
						PCRE2_UCHAR buf[256];
						pcre2_get_error_message(ec, buf, sizeof buf);
						throw ValueError(fn + ": bad regular expression in #" + name + where() + ": " + (const char *)buf + " (at " + std::to_string(eo) + " in '" + pr.bStr + "')", l, c);
					}
				}
			}
			q.preds[p].push_back(std::move(pr));
		}
	}
}

bool regexFind(pcre2_code *re, const std::string &s, const std::string &fn, int l, int c) {
	pcre2_match_data *md = pcre2_match_data_create_from_pattern(re, nullptr);
	pcre2_match_context *mc = pcre2_match_context_create(nullptr);
	pcre2_set_match_limit(mc, 1000000);
	pcre2_set_depth_limit(mc, 10000);
	int rc = pcre2_match(re, (PCRE2_SPTR)s.data(), s.size(), 0, 0, md, mc);
	pcre2_match_context_free(mc);
	pcre2_match_data_free(md);
	if (rc >= 0)
		return true;
	if (rc == PCRE2_ERROR_NOMATCH)
		return false;
	throw ValueError(fn + ": a #match? regular expression failed on a node text (error " + std::to_string(rc) + "; too expensive or invalid text)", l, c);
}

std::string textOf(const TreeH &t, TSNode n) {
	uint32_t s = ts_node_start_byte(n), e = ts_node_end_byte(n);
	return t.src.substr(s, e - s);
}

bool predsHold(const QueryH &q, const TreeP &t, uint32_t pattern, const TSQueryCapture *caps, uint32_t ncaps, const std::string &fn, int l, int c) {
	for (const Pred &p : q.preds[pattern]) {
		std::vector<std::string> a, b;
		for (uint32_t i = 0; i < ncaps; i++) {
			if (caps[i].index == p.cap)
				a.push_back(textOf(*t, caps[i].node));
			if (p.bIsCap && caps[i].index == p.bCap)
				b.push_back(textOf(*t, caps[i].node));
		}
		if (a.empty())
			continue; // an optional capture that did not match: the predicate does not apply
		bool any = false, all = true;
		for (size_t i = 0; i < a.size(); i++) {
			bool r;
			switch (p.kind) {
			case Pred::EQ: {
				if (p.bIsCap && b.empty())
					r = true;
				else
					r = a[i] == (p.bIsCap ? b[std::min(i, b.size() - 1)] : p.bStr);
				break;
			}
			case Pred::MATCH: r = regexFind(p.re, a[i], fn, l, c); break;
			default: r = std::find(p.set.begin(), p.set.end(), a[i]) != p.set.end(); break;
			}
			if (p.negate)
				r = !r;
			any = any || r;
			all = all && r;
		}
		if (!(p.any ? any : all))
			return false;
	}
	return true;
}

struct Cursor {
	TSQueryCursor *c = ts_query_cursor_new();
	~Cursor() { ts_query_cursor_delete(c); }
};

void setRange(Cursor &cur, Args &a, size_t at, const TreeH &t, const std::string &fn) {
	if (a.has(at) || a.has(at + 1)) {
		size_t s = a.has(at) ? checkByte(t, a.i(at), "start_byte", fn, a.line, a.col) : 0;
		size_t e = a.has(at + 1) ? checkByte(t, a.i(at + 1), "end_byte", fn, a.line, a.col) : t.src.size();
		if (s > e)
			throw ValueError(fn + ": start_byte is after end_byte", a.line, a.col);
		ts_query_cursor_set_byte_range(cur.c, (uint32_t)s, (uint32_t)e);
	}
}

CapH makeCap(const QueryP &q, const TreeP &t, const TSQueryCapture &c) {
	return CapH{q->names[c.index], c.index, c.node, t};
}

} // namespace

extern "C" void YlangLoadModule(std::shared_ptr<Env> env, const std::vector<std::string> &symbols) {
	Module m(env, symbols, "TreeSitter", "Incremental parsing with tree-sitter: Language, Parser, Tree, Node, TreeCursor and Query.");
	m.version("0.1.1");

	m.enumeration("SymbolType", "The kind of a grammar symbol (Language.symbol_type).", {{"REGULAR", TSSymbolTypeRegular}, {"ANONYMOUS", TSSymbolTypeAnonymous}, {"SUPERTYPE", TSSymbolTypeSupertype}, {"AUXILIARY", TSSymbolTypeAuxiliary}});
	m.value("LANGUAGE_VERSION", Value::Int(TREE_SITTER_LANGUAGE_VERSION), "int", "The newest grammar ABI version this tree-sitter reads.");
	m.value("MIN_LANGUAGE_VERSION", Value::Int(TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION), "int", "The oldest grammar ABI version this tree-sitter reads.");

	Class &L = m.cls("Language", "A loaded grammar. Offsets in every object of this module are UTF-8 bytes. It stays loaded while a Parser, Tree or Query uses it.");
	Class &P = m.cls("Parser", "Turns text into a Tree with one Language.");
	Class &T = m.cls("Tree", "A syntax tree with the text it was parsed from. It keeps its Language alive; its Nodes keep it alive.");
	Class &N = m.cls("Node", "One node of a Tree. It keeps the Tree alive. Offsets are UTF-8 bytes; columns are bytes.");
	Class &C = m.cls("TreeCursor", "A cursor that walks a Tree without making a Node for every step.");
	Class &Q = m.cls("Query", "A compiled tree-sitter query (patterns with @captures) for one Language.");
	Class &K = m.cls("Capture", "A node captured by a query, with the capture's name.");
	Class &M = m.cls("Match", "One match of a query pattern: its captures in pattern order.");
	gLang = &L; gTree = &T; gNode = &N; gCursor = &C; gCap = &K; gMatch = &M;

	// ---------------- Language ----------------
	L.resource(dropRef<LangH>);
	L.ctor({{"source", "str"}, {"grammar?", "str"}}, "Load an installed grammar by name ('c', 'lua', 'markdown_inline': the file libtree-sitter-<name>), or a grammar library by path. The symbol is tree_sitter_<name>; for a path the name comes from the file name unless grammar names it. Loading a library runs its code: load only grammars you trust.", [](Args &a) -> void * {
		return newRef(loadLanguage(a.s(0), a.has(1) ? a.s(1) : "", "TreeSitter.Language", a.line, a.col));
	});
	L.staticFn("available", {}, "list[str]", "The names of the grammars installed in the usual library folders, sorted.", [](Args &) {
		std::vector<Value> out;
		for (const auto &s : availableGrammars())
			out.push_back(Value::String(s));
		return Value::List(out);
	});
	L.method("name", {}, "str", "The grammar's own name (from its metadata, else the name it was loaded by).", [](Args &a) {
		LangH &l = ref<LangH>(a);
		const char *n = ts_language_name(l.lang);
		return Value::String(n ? n : l.name);
	});
	L.method("abi_version", {}, "int", "The grammar's ABI version.", [](Args &a) { return Value::Int(ts_language_abi_version(ref<LangH>(a).lang)); });
	L.method("symbol_count", {}, "int", "The number of node kinds (symbols), ids 0 .. count - 1.", [](Args &a) { return Value::Int(ts_language_symbol_count(ref<LangH>(a).lang)); });
	L.method("symbol_name", {{"id", "int"}}, "str", "The name of the symbol with this id.", [](Args &a) {
		LangH &l = ref<LangH>(a);
		if (a.i(0) < 0 || a.i(0) >= ts_language_symbol_count(l.lang))
			throw IndexError("TreeSitter.Language.symbol_name: id " + std::to_string(a.i(0)) + " is outside 0.." + std::to_string(ts_language_symbol_count(l.lang)), a.line, a.col);
		const char *n = ts_language_symbol_name(l.lang, (TSSymbol)a.i(0));
		return Value::String(n ? n : "");
	});
	L.method("symbol_id", {{"name", "str"}, {"named", "bool"}}, "int", "The id of a node kind by name (named: a named node, else an anonymous token); 0 when the grammar has none.", [](Args &a) {
		const std::string n = a.s(0);
		return Value::Int(ts_language_symbol_for_name(ref<LangH>(a).lang, n.data(), (uint32_t)n.size(), a.b(1)));
	});
	L.method("symbol_type", {{"id", "int"}}, "int", "A SymbolType value for the symbol id.", [](Args &a) {
		LangH &l = ref<LangH>(a);
		if (a.i(0) < 0 || a.i(0) >= ts_language_symbol_count(l.lang))
			throw IndexError("TreeSitter.Language.symbol_type: id " + std::to_string(a.i(0)) + " is outside the symbols", a.line, a.col);
		return Value::Int(ts_language_symbol_type(l.lang, (TSSymbol)a.i(0)));
	});
	L.method("field_names", {}, "list[str]", "The names of the grammar's fields.", [](Args &a) {
		LangH &l = ref<LangH>(a);
		std::vector<Value> out;
		for (uint32_t i = 1; i <= ts_language_field_count(l.lang); i++)
			out.push_back(str(ts_language_field_name_for_id(l.lang, (TSFieldId)i)));
		return Value::List(out);
	});
	L.method("node_kinds", {{"named?", "bool"}}, "list[str]", "The distinct names of the node kinds; only the named ones unless named is false.", [](Args &a) {
		LangH &l = ref<LangH>(a);
		bool onlyNamed = !a.has(0) || a.b(0);
		std::set<std::string> seen;
		std::vector<Value> out;
		for (uint32_t i = 0; i < ts_language_symbol_count(l.lang); i++) {
			TSSymbolType t = ts_language_symbol_type(l.lang, (TSSymbol)i);
			if (t == TSSymbolTypeAuxiliary || (onlyNamed && t != TSSymbolTypeRegular && t != TSSymbolTypeSupertype))
				continue;
			const char *n = ts_language_symbol_name(l.lang, (TSSymbol)i);
			if (n && seen.insert(n).second)
				out.push_back(Value::String(n));
		}
		return Value::List(out);
	});

	// ---------------- Parser ----------------
	P.resource(dropRef<ParserH>);
	P.ctor({{"language", "Language"}}, "A parser for this Language.", [&L](Args &a) -> void * {
		LangP lang = *a.handle<LangP>(0, L);
		auto h = std::make_shared<ParserH>();
		h->p = newParser(lang, a.line, a.col);
		h->lang = lang;
		return newRef(h);
	});
	P.method("language", {}, "Language", "The parser's Language.", [](Args &a) { return langValue(ref<ParserH>(a).lang); });
	P.method("parse", {{"text", "str"}}, "Tree", "Parse text into a Tree. Errors in the text do not raise: the Tree has ERROR and missing nodes (has_error()).", [](Args &a) {
		ParserH &p = ref<ParserH>(a);
		std::string s = a.s(0);
		checkSize(s, "TreeSitter.Parser.parse", a.line, a.col);
		ts_parser_reset(p.p);
		TSTree *t = ts_parser_parse_string(p.p, nullptr, s.data(), (uint32_t)s.size());
		if (!t)
			throw ValueError("TreeSitter.Parser.parse: the parser produced no tree", a.line, a.col);
		return makeTree(t, p.lang, std::move(s));
	});
	P.method("reparse", {{"tree", "Tree"}, {"start_byte", "int"}, {"old_end_byte", "int"}, {"new_text", "str"}}, "Tree", "Replace the bytes start_byte..old_end_byte of the tree's text with new_text and parse again, reusing the unchanged parts. Returns a new Tree (the old one stays valid); its changed_ranges() say what differs.", [&T](Args &a) {
		ParserH &p = ref<ParserH>(a);
		TreeH &old = refArg<TreeH>(a, 0, T);
		const std::string fn = "TreeSitter.Parser.reparse";
		if (old.lang->lang != p.lang->lang)
			throw ValueError(fn + ": the tree was parsed with another Language", a.line, a.col);
		size_t s = checkByte(old, a.i(1), "start_byte", fn, a.line, a.col), oe = checkByte(old, a.i(2), "old_end_byte", fn, a.line, a.col);
		if (s > oe)
			throw ValueError(fn + ": start_byte is after old_end_byte", a.line, a.col);
		if (isCont(old.src, s) || isCont(old.src, oe))
			throw ValueError(fn + ": an edit boundary is inside a multi-byte character", a.line, a.col);
		std::string nt = a.s(3);
		std::string ns = old.src.substr(0, s) + nt + old.src.substr(oe);
		checkSize(ns, fn, a.line, a.col);
		TSTree *cp = ts_tree_copy(old.tree);
		auto sp = pointOf(old.src, s), oep = pointOf(old.src, oe), nep = pointOf(ns, s + nt.size());
		TSInputEdit ed{(uint32_t)s, (uint32_t)oe, (uint32_t)(s + nt.size()), {sp.first, sp.second}, {oep.first, oep.second}, {nep.first, nep.second}};
		ts_tree_edit(cp, &ed);
		ts_parser_reset(p.p);
		TSTree *t = ts_parser_parse_string(p.p, cp, ns.data(), (uint32_t)ns.size());
		if (!t) {
			ts_tree_delete(cp);
			throw ValueError(fn + ": the parser produced no tree", a.line, a.col);
		}
		auto th = std::make_shared<TreeH>();
		uint32_t n = 0;
		TSRange *r = ts_tree_get_changed_ranges(cp, t, &n);
		for (uint32_t i = 0; i < n; i++)
			th->changed.push_back({r[i].start_byte, r[i].end_byte});
		free(r);
		ts_tree_delete(cp);
		th->tree = t;
		th->lang = p.lang;
		th->src = std::move(ns);
		return gTree->make(newRef(th));
	});

	// ---------------- Tree ----------------
	T.resource(dropRef<TreeH>);
	T.ctor({}, "A Tree comes from Parser.parse(text) or TreeSitter.parse(language, text).", [](Args &a) -> void * { throw TypeError("TreeSitter.Tree: use Parser.parse(text)", a.line, a.col); });
	T.method("root_node", {}, "Node", "The root node.", [](Args &a) {
		auto t = *a.handle<TreeP>();
		return nodeValue(t, ts_tree_root_node(t->tree));
	});
	T.method("text", {}, "str", "The text that was parsed.", [](Args &a) { return Value::String(ref<TreeH>(a).src); });
	T.method("language", {}, "Language", "The Language of the tree.", [](Args &a) { return langValue(ref<TreeH>(a).lang); });
	T.method("sexp", {}, "str", "The tree as an s-expression.", [](Args &a) {
		TreeH &t = ref<TreeH>(a);
		char *s = ts_node_string(ts_tree_root_node(t.tree));
		std::string r = s;
		free(s);
		return Value::String(r);
	});
	T.method("has_error", {}, "bool", "True when the tree has an ERROR or missing node.", [](Args &a) { return Value::Bool(ts_node_has_error(ts_tree_root_node(ref<TreeH>(a).tree))); });
	T.method("slice", {{"start_byte", "int"}, {"end_byte", "int"}}, "str", "The text between two byte offsets. A boundary inside a multi-byte character raises ValueError.", [](Args &a) {
		TreeH &t = ref<TreeH>(a);
		const std::string fn = "TreeSitter.Tree.slice";
		size_t s = checkByte(t, a.i(0), "start_byte", fn, a.line, a.col), e = checkByte(t, a.i(1), "end_byte", fn, a.line, a.col);
		return Value::String(sliceChecked(t, s, e, fn, a.line, a.col));
	});
	T.method("char_offset", {{"byte_offset", "int"}}, "int", "The number of characters (code points) before a byte offset. Raises ValueError inside a multi-byte character.", [](Args &a) {
		TreeH &t = ref<TreeH>(a);
		const std::string fn = "TreeSitter.Tree.char_offset";
		size_t b = checkByte(t, a.i(0), "byte_offset", fn, a.line, a.col);
		if (isCont(t.src, b))
			throw ValueError(fn + ": byte offset " + std::to_string(b) + " is inside a multi-byte character", a.line, a.col);
		long long n = 0;
		for (size_t i = 0; i < b; i++)
			if (!isCont(t.src, i))
				n++;
		return Value::Int(n);
	});
	T.method("byte_offset", {{"char_offset", "int"}}, "int", "The byte offset of the character with this index (the text length for the end).", [](Args &a) {
		TreeH &t = ref<TreeH>(a);
		long long want = a.i(0), n = 0;
		if (want < 0)
			throw IndexError("TreeSitter.Tree.byte_offset: negative character offset", a.line, a.col);
		for (size_t i = 0; i <= t.src.size(); i++) {
			if (i == t.src.size() || !isCont(t.src, i)) {
				if (n == want)
					return Value::Int((long long)i);
				n++;
			}
		}
		throw IndexError("TreeSitter.Tree.byte_offset: character offset " + std::to_string(want) + " is past the end of the text", a.line, a.col);
	});
	T.method("char_column", {{"row", "int"}, {"byte_column", "int"}}, "int", "A byte column of a row as a column in characters.", [](Args &a) {
		TreeH &t = ref<TreeH>(a);
		const std::string fn = "TreeSitter.Tree.char_column";
		size_t ls = 0;
		for (long long r = 0; r < a.i(0); r++) {
			size_t nl = t.src.find('\n', ls);
			if (nl == std::string::npos)
				throw IndexError(fn + ": row " + std::to_string(a.i(0)) + " does not exist", a.line, a.col);
			ls = nl + 1;
		}
		size_t le = t.src.find('\n', ls);
		size_t len = (le == std::string::npos ? t.src.size() : le) - ls;
		if (a.i(1) < 0 || (size_t)a.i(1) > len)
			throw IndexError(fn + ": column " + std::to_string(a.i(1)) + " is outside the row", a.line, a.col);
		size_t b = ls + (size_t)a.i(1);
		if (isCont(t.src, b))
			throw ValueError(fn + ": the column is inside a multi-byte character", a.line, a.col);
		long long n = 0;
		for (size_t i = ls; i < b; i++)
			if (!isCont(t.src, i))
				n++;
		return Value::Int(n);
	});
	T.method("changed_ranges", {}, "list[list[int]]", "For a tree made by Parser.reparse: the [start_byte, end_byte] ranges whose structure changed (empty for other trees).", [](Args &a) {
		std::vector<Value> out;
		for (const auto &r : ref<TreeH>(a).changed)
			out.push_back(Value::List({Value::Int(r.first), Value::Int(r.second)}));
		return Value::List(out);
	});
	T.method("walk", {}, "TreeCursor", "A cursor at the root.", [](Args &a) {
		auto t = *a.handle<TreeP>();
		return gCursor->make(new CursorH(ts_tree_root_node(t->tree), t));
	});

	m.fn("parse", {{"language", "str"}, {"text", "str"}}, "Tree", "Load the installed grammar by name and parse text with it.", [](Args &a) {
		LangP lang = loadLanguage(a.s(0), "", "TreeSitter.parse", a.line, a.col);
		std::string s = a.s(1);
		checkSize(s, "TreeSitter.parse", a.line, a.col);
		TSParser *p = newParser(lang, a.line, a.col);
		TSTree *t = ts_parser_parse_string(p, nullptr, s.data(), (uint32_t)s.size());
		ts_parser_delete(p);
		if (!t)
			throw ValueError("TreeSitter.parse: the parser produced no tree", a.line, a.col);
		return makeTree(t, lang, std::move(s));
	});

	// ---------------- Node ----------------
	N.resource([](void *p) { delete static_cast<NodeH *>(p); });
	N.ctor({}, "A Node comes from Tree.root_node() and the navigation methods.", [](Args &a) -> void * { throw TypeError("TreeSitter.Node: use Tree.root_node()", a.line, a.col); });
	N.method("type", {}, "str", "The node kind, e.g. 'identifier' or '+'.", [](Args &a) { return Value::String(ts_node_type(nodeOf(a).n)); });
	N.method("grammar_type", {}, "str", "The kind before aliases were applied.", [](Args &a) { return Value::String(ts_node_grammar_type(nodeOf(a).n)); });
	N.method("__to_string__", {}, "str", "Node(type, start_byte..end_byte).", [](Args &a) {
		NodeH &n = nodeOf(a);
		return Value::String(std::string("Node(") + ts_node_type(n.n) + ", " + std::to_string(ts_node_start_byte(n.n)) + ".." + std::to_string(ts_node_end_byte(n.n)) + ")");
	});
	N.method("kind_id", {}, "int", "The numeric id of the kind.", [](Args &a) { return Value::Int(ts_node_symbol(nodeOf(a).n)); });
	N.method("id", {}, "int", "An id that is the same for the same node of the same tree.", [](Args &a) { return Value::Int((long long)(uintptr_t)nodeOf(a).n.id); });
	N.method("equals", {{"other", "Node"}}, "bool", "True when both are the same node of the same tree.", [&N](Args &a) { return Value::Bool(ts_node_eq(nodeOf(a).n, a.handle<NodeH>(0, N)->n)); });
	N.method("is_named", {}, "bool", "True for a named node (not an anonymous token such as '+').", [](Args &a) { return Value::Bool(ts_node_is_named(nodeOf(a).n)); });
	N.method("is_missing", {}, "bool", "True for a node the parser inserted to repair the text.", [](Args &a) { return Value::Bool(ts_node_is_missing(nodeOf(a).n)); });
	N.method("is_extra", {}, "bool", "True for an extra node such as a comment.", [](Args &a) { return Value::Bool(ts_node_is_extra(nodeOf(a).n)); });
	N.method("is_error", {}, "bool", "True for an ERROR node.", [](Args &a) { return Value::Bool(ts_node_is_error(nodeOf(a).n)); });
	N.method("has_error", {}, "bool", "True when the node or anything below it is an ERROR or missing node.", [](Args &a) { return Value::Bool(ts_node_has_error(nodeOf(a).n)); });
	N.method("text", {}, "str", "The source text of the node.", [](Args &a) {
		NodeH &n = nodeOf(a);
		return Value::String(textOf(*n.t, n.n));
	});
	N.method("start_byte", {}, "int", "Start offset in UTF-8 bytes.", [](Args &a) { return Value::Int(ts_node_start_byte(nodeOf(a).n)); });
	N.method("end_byte", {}, "int", "End offset in UTF-8 bytes (exclusive).", [](Args &a) { return Value::Int(ts_node_end_byte(nodeOf(a).n)); });
	N.method("start_row", {}, "int", "Row of the start, from 0.", [](Args &a) { return Value::Int(ts_node_start_point(nodeOf(a).n).row); });
	N.method("start_column", {}, "int", "Column of the start in bytes, from 0.", [](Args &a) { return Value::Int(ts_node_start_point(nodeOf(a).n).column); });
	N.method("end_row", {}, "int", "Row of the end.", [](Args &a) { return Value::Int(ts_node_end_point(nodeOf(a).n).row); });
	N.method("end_column", {}, "int", "Column of the end in bytes.", [](Args &a) { return Value::Int(ts_node_end_point(nodeOf(a).n).column); });
	N.method("start_point", {}, "tuple[int, int]", "(row, column) of the start.", [](Args &a) {
		TSPoint p = ts_node_start_point(nodeOf(a).n);
		return Value::Tuple({Value::Int(p.row), Value::Int(p.column)});
	});
	N.method("end_point", {}, "tuple[int, int]", "(row, column) of the end.", [](Args &a) {
		TSPoint p = ts_node_end_point(nodeOf(a).n);
		return Value::Tuple({Value::Int(p.row), Value::Int(p.column)});
	});
	N.method("child_count", {}, "int", "The number of children, anonymous tokens included.", [](Args &a) { return Value::Int(ts_node_child_count(nodeOf(a).n)); });
	N.method("named_child_count", {}, "int", "The number of named children.", [](Args &a) { return Value::Int(ts_node_named_child_count(nodeOf(a).n)); });
	N.method("child", {{"index", "int"}}, "Node", "The child at index (IndexError outside 0..child_count - 1).", [](Args &a) {
		NodeH &n = nodeOf(a);
		if (a.i(0) < 0 || a.i(0) >= ts_node_child_count(n.n))
			throw IndexError("TreeSitter.Node.child: index " + std::to_string(a.i(0)) + " is outside 0.." + std::to_string(ts_node_child_count(n.n)), a.line, a.col);
		return nodeValue(n.t, ts_node_child(n.n, (uint32_t)a.i(0)));
	});
	N.method("named_child", {{"index", "int"}}, "Node", "The named child at index (IndexError outside range).", [](Args &a) {
		NodeH &n = nodeOf(a);
		if (a.i(0) < 0 || a.i(0) >= ts_node_named_child_count(n.n))
			throw IndexError("TreeSitter.Node.named_child: index " + std::to_string(a.i(0)) + " is outside 0.." + std::to_string(ts_node_named_child_count(n.n)), a.line, a.col);
		return nodeValue(n.t, ts_node_named_child(n.n, (uint32_t)a.i(0)));
	});
	N.method("children", {}, "list[Node]", "All children.", [](Args &a) {
		NodeH &n = nodeOf(a);
		std::vector<TSNode> v;
		for (uint32_t i = 0; i < ts_node_child_count(n.n); i++)
			v.push_back(ts_node_child(n.n, i));
		return nodeList(n.t, v);
	});
	N.method("named_children", {}, "list[Node]", "The named children.", [](Args &a) {
		NodeH &n = nodeOf(a);
		std::vector<TSNode> v;
		for (uint32_t i = 0; i < ts_node_named_child_count(n.n); i++)
			v.push_back(ts_node_named_child(n.n, i));
		return nodeList(n.t, v);
	});
	auto fieldId = [](NodeH &n, const std::string &name, const char *fn, Args &a) {
		TSFieldId id = ts_language_field_id_for_name(n.t->lang->lang, name.data(), (uint32_t)name.size());
		if (!id)
			throw KeyError(std::string("TreeSitter.Node.") + fn + ": the grammar has no field '" + name + "' (Language.field_names() lists them)", a.line, a.col);
		return id;
	};
	N.method("child_by_field", {{"name", "str"}}, "Node | None", "The child in a field ('name', 'body', ...), None when this node has none there. KeyError for a field the grammar does not have.", [fieldId](Args &a) {
		NodeH &n = nodeOf(a);
		return nodeValue(n.t, ts_node_child_by_field_id(n.n, fieldId(n, a.s(0), "child_by_field", a)));
	});
	N.method("children_by_field", {{"name", "str"}}, "list[Node]", "All children in a field (some fields hold several).", [fieldId](Args &a) {
		NodeH &n = nodeOf(a);
		TSFieldId id = fieldId(n, a.s(0), "children_by_field", a);
		std::vector<TSNode> v;
		for (uint32_t i = 0; i < ts_node_child_count(n.n); i++)
			if (ts_node_field_name_for_child(n.n, i) && ts_language_field_id_for_name(n.t->lang->lang, ts_node_field_name_for_child(n.n, i), (uint32_t)strlen(ts_node_field_name_for_child(n.n, i))) == id)
				v.push_back(ts_node_child(n.n, i));
		return nodeList(n.t, v);
	});
	N.method("field_name_of_child", {{"index", "int"}}, "str | None", "The field name of the child at index, or None.", [](Args &a) {
		NodeH &n = nodeOf(a);
		if (a.i(0) < 0 || a.i(0) >= ts_node_child_count(n.n))
			throw IndexError("TreeSitter.Node.field_name_of_child: index " + std::to_string(a.i(0)) + " is outside the children", a.line, a.col);
		return str(ts_node_field_name_for_child(n.n, (uint32_t)a.i(0)));
	});
	N.method("has_field", {{"name", "str"}}, "bool", "True when the node has a child in this field. KeyError for a field the grammar does not have.", [fieldId](Args &a) {
		NodeH &n = nodeOf(a);
		return Value::Bool(!ts_node_is_null(ts_node_child_by_field_id(n.n, fieldId(n, a.s(0), "has_field", a))));
	});
	N.method("require_field", {{"name", "str"}}, "Node", "The child in a field; ValueError when the node has none (a strict native program cannot hold a Node | None: ask has_field first, or use child_by_field).", [fieldId](Args &a) {
		NodeH &n = nodeOf(a);
		TSNode c = ts_node_child_by_field_id(n.n, fieldId(n, a.s(0), "require_field", a));
		if (ts_node_is_null(c))
			throw ValueError(std::string("TreeSitter.Node.require_field: the ") + ts_node_type(n.n) + " node has no '" + a.s(0) + "' child", a.line, a.col);
		return nodeValue(n.t, c);
	});
	N.method("has_parent", {}, "bool", "False for the root.", [](Args &a) { return Value::Bool(!ts_node_is_null(ts_node_parent(nodeOf(a).n))); });
	N.method("require_parent", {}, "Node", "The parent; ValueError for the root.", [](Args &a) {
		NodeH &n = nodeOf(a);
		TSNode p = ts_node_parent(n.n);
		if (ts_node_is_null(p))
			throw ValueError("TreeSitter.Node.require_parent: the root node has no parent", a.line, a.col);
		return nodeValue(n.t, p);
	});
	N.method("parent", {}, "Node | None", "The parent, None for the root.", [](Args &a) {
		NodeH &n = nodeOf(a);
		return nodeValue(n.t, ts_node_parent(n.n));
	});
	N.method("next_sibling", {}, "Node | None", "The next sibling or None.", [](Args &a) { NodeH &n = nodeOf(a); return nodeValue(n.t, ts_node_next_sibling(n.n)); });
	N.method("prev_sibling", {}, "Node | None", "The previous sibling or None.", [](Args &a) { NodeH &n = nodeOf(a); return nodeValue(n.t, ts_node_prev_sibling(n.n)); });
	N.method("next_named_sibling", {}, "Node | None", "The next named sibling or None.", [](Args &a) { NodeH &n = nodeOf(a); return nodeValue(n.t, ts_node_next_named_sibling(n.n)); });
	N.method("prev_named_sibling", {}, "Node | None", "The previous named sibling or None.", [](Args &a) { NodeH &n = nodeOf(a); return nodeValue(n.t, ts_node_prev_named_sibling(n.n)); });
	N.method("descendant_for_byte_range", {{"start_byte", "int"}, {"end_byte", "int"}, {"named?", "bool"}}, "Node", "The smallest node that spans the byte range (the smallest named one when named is true).", [](Args &a) {
		NodeH &n = nodeOf(a);
		const std::string fn = "TreeSitter.Node.descendant_for_byte_range";
		size_t s = checkByte(*n.t, a.i(0), "start_byte", fn, a.line, a.col), e = checkByte(*n.t, a.i(1), "end_byte", fn, a.line, a.col);
		if (s > e)
			throw ValueError(fn + ": start_byte is after end_byte", a.line, a.col);
		bool named = a.has(2) && a.b(2);
		return nodeValue(n.t, named ? ts_node_named_descendant_for_byte_range(n.n, (uint32_t)s, (uint32_t)e) : ts_node_descendant_for_byte_range(n.n, (uint32_t)s, (uint32_t)e));
	});
	N.method("descendant_for_point_range", {{"start_row", "int"}, {"start_column", "int"}, {"end_row", "int"}, {"end_column", "int"}, {"named?", "bool"}}, "Node", "The smallest node that spans the (row, byte column) range.", [](Args &a) {
		NodeH &n = nodeOf(a);
		for (int i = 0; i < 4; i++)
			if (a.i(i) < 0 || a.i(i) > 0x7fffffff)
				throw IndexError("TreeSitter.Node.descendant_for_point_range: row and column must be 0 or more", a.line, a.col);
		TSPoint s{(uint32_t)a.i(0), (uint32_t)a.i(1)}, e{(uint32_t)a.i(2), (uint32_t)a.i(3)};
		bool named = a.has(4) && a.b(4);
		return nodeValue(n.t, named ? ts_node_named_descendant_for_point_range(n.n, s, e) : ts_node_descendant_for_point_range(n.n, s, e));
	});
	N.method("descendants", {{"named?", "bool"}}, "list[Node]", "Every node below this one in document order (parents before children); only the named ones when named is true.", [](Args &a) {
		NodeH &n = nodeOf(a);
		bool named = a.has(0) && a.b(0);
		TSTreeCursor c = ts_tree_cursor_new(n.n);
		std::vector<TSNode> v;
		bool down = ts_tree_cursor_goto_first_child(&c);
		while (down) {
			TSNode cur = ts_tree_cursor_current_node(&c);
			if (!named || ts_node_is_named(cur))
				v.push_back(cur);
			if (ts_tree_cursor_goto_first_child(&c))
				continue;
			while (!ts_tree_cursor_goto_next_sibling(&c)) {
				if (!ts_tree_cursor_goto_parent(&c)) {
					down = false;
					break;
				}
			}
		}
		ts_tree_cursor_delete(&c);
		return nodeList(n.t, v);
	});
	N.method("sexp", {}, "str", "The node as an s-expression.", [](Args &a) {
		char *s = ts_node_string(nodeOf(a).n);
		std::string r = s;
		free(s);
		return Value::String(r);
	});
	N.method("walk", {}, "TreeCursor", "A cursor that starts at this node and stays inside it.", [](Args &a) {
		NodeH &n = nodeOf(a);
		return gCursor->make(new CursorH(n.n, n.t));
	});

	// ---------------- TreeCursor ----------------
	C.resource([](void *p) { delete static_cast<CursorH *>(p); });
	C.ctor({}, "A TreeCursor comes from Tree.walk() or Node.walk().", [](Args &a) -> void * { throw TypeError("TreeSitter.TreeCursor: use Tree.walk()", a.line, a.col); });
	auto cur = [](Args &a) -> CursorH & { return *a.handle<CursorH>(); };
	C.method("node", {}, "Node", "The node the cursor is at.", [cur](Args &a) { CursorH &c = cur(a); return nodeValue(c.t, ts_tree_cursor_current_node(&c.c)); });
	C.method("field_name", {}, "str | None", "The field name of the current node in its parent, or None.", [cur](Args &a) { return str(ts_tree_cursor_current_field_name(&cur(a).c)); });
	C.method("depth", {}, "int", "Steps from the cursor's start node (0 there).", [cur](Args &a) { return Value::Int(ts_tree_cursor_current_depth(&cur(a).c)); });
	C.method("goto_first_child", {}, "bool", "Move to the first child; false (and no move) when there is none.", [cur](Args &a) { return Value::Bool(ts_tree_cursor_goto_first_child(&cur(a).c)); });
	C.method("goto_last_child", {}, "bool", "Move to the last child; false when there is none.", [cur](Args &a) { return Value::Bool(ts_tree_cursor_goto_last_child(&cur(a).c)); });
	C.method("goto_next_sibling", {}, "bool", "Move to the next sibling; false when there is none.", [cur](Args &a) { return Value::Bool(ts_tree_cursor_goto_next_sibling(&cur(a).c)); });
	C.method("goto_previous_sibling", {}, "bool", "Move to the previous sibling; false when there is none.", [cur](Args &a) { return Value::Bool(ts_tree_cursor_goto_previous_sibling(&cur(a).c)); });
	C.method("goto_parent", {}, "bool", "Move to the parent; false at the start node.", [cur](Args &a) { return Value::Bool(ts_tree_cursor_goto_parent(&cur(a).c)); });
	C.method("reset", {{"node", "Node"}}, "None", "Move the cursor to a node of the same tree and make it the new start.", [cur, &N](Args &a) {
		CursorH &c = cur(a);
		NodeH &n = *a.handle<NodeH>(0, N);
		if (n.t->tree != c.t->tree)
			throw ValueError("TreeSitter.TreeCursor.reset: the node is from another tree", a.line, a.col);
		ts_tree_cursor_reset(&c.c, n.n);
		return Value::None();
	});

	// ---------------- Query ----------------
	Q.resource(dropRef<QueryH>);
	Q.ctor({{"language", "Language"}, {"source", "str"}}, "Compile query text. Raises ValueError with line, column and the line of text for a syntax error, an unknown node type or field, or an impossible pattern. Predicates: #eq? #match? #any-of?, their not- forms, and #any-eq? #any-match? for quantified captures; #set! style directives are ignored.", [&L](Args &a) -> void * {
		LangP lang = *a.handle<LangP>(0, L);
		std::string src = a.s(1);
		checkSize(src, "TreeSitter.Query", a.line, a.col);
		uint32_t off = 0;
		TSQueryError err = TSQueryErrorNone;
		TSQuery *q = ts_query_new(lang->lang, src.data(), (uint32_t)src.size(), &off, &err);
		if (!q)
			queryFail(src, off, err, "TreeSitter.Query", a.line, a.col);
		auto h = std::make_shared<QueryH>();
		h->q = q;
		h->lang = lang;
		for (uint32_t i = 0; i < ts_query_capture_count(q); i++) {
			uint32_t len;
			const char *n = ts_query_capture_name_for_id(q, i, &len);
			h->names.push_back(std::string(n, len));
		}
		buildPredicates(*h, src, "TreeSitter.Query", a.line, a.col);
		return newRef(h);
	});
	Q.method("pattern_count", {}, "int", "The number of patterns in the query.", [](Args &a) { return Value::Int(ts_query_pattern_count(ref<QueryH>(a).q)); });
	Q.method("capture_names", {}, "list[str]", "The capture names (without @), in order of first use.", [](Args &a) {
		std::vector<Value> out;
		for (const auto &n : ref<QueryH>(a).names)
			out.push_back(Value::String(n));
		return Value::List(out);
	});
	Q.method("captures", {{"node", "Node"}, {"start_byte?", "int"}, {"end_byte?", "int"}}, "list[Capture]", "Every capture of every match below node, in document order (an outer node before the nodes inside it), after the predicates; a node captured twice under one name is listed once. start_byte and end_byte limit the search to that range of the text.", [&N](Args &a) {
		QueryP q = *a.handle<QueryP>();
		NodeH &n = *a.handle<NodeH>(0, N);
		const std::string fn = "TreeSitter.Query.captures";
		if (n.t->lang->lang != q->lang->lang)
			throw ValueError(fn + ": the node is from a tree of another Language", a.line, a.col);
		Cursor cur;
		setRange(cur, a, 1, *n.t, fn);
		ts_query_cursor_exec(cur.c, q->q, n.n);
		// Built from whole matches: next_capture would report captures of a match that is not complete yet, and the
		// predicates can only be judged on a complete one. Sorted by position, one entry per node and capture.
		std::vector<CapH> found;
		std::set<std::pair<const void *, uint32_t>> seen;
		TSQueryMatch mt;
		while (ts_query_cursor_next_match(cur.c, &mt)) {
			if (!predsHold(*q, n.t, mt.pattern_index, mt.captures, mt.capture_count, fn, a.line, a.col))
				continue;
			for (uint16_t i = 0; i < mt.capture_count; i++)
				if (seen.insert({mt.captures[i].node.id, mt.captures[i].index}).second)
					found.push_back(makeCap(q, n.t, mt.captures[i]));
		}
		std::stable_sort(found.begin(), found.end(), [](const CapH &x, const CapH &y) {
			uint32_t xs = ts_node_start_byte(x.n), ys = ts_node_start_byte(y.n);
			return xs != ys ? xs < ys : ts_node_end_byte(x.n) > ts_node_end_byte(y.n);
		});
		std::vector<Value> out;
		for (auto &c : found)
			out.push_back(gCap->make(new CapH(std::move(c))));
		if (ts_query_cursor_did_exceed_match_limit(cur.c))
			throw ValueError(fn + ": the query exceeded the match limit of tree-sitter (too many overlapping matches); narrow it or search a smaller range", a.line, a.col);
		return Value::List(out);
	});
	Q.method("matches", {{"node", "Node"}, {"start_byte?", "int"}, {"end_byte?", "int"}}, "list[Match]", "Every match of every pattern below node, in order, after the predicates.", [&N](Args &a) {
		QueryP q = *a.handle<QueryP>();
		NodeH &n = *a.handle<NodeH>(0, N);
		const std::string fn = "TreeSitter.Query.matches";
		if (n.t->lang->lang != q->lang->lang)
			throw ValueError(fn + ": the node is from a tree of another Language", a.line, a.col);
		Cursor cur;
		setRange(cur, a, 1, *n.t, fn);
		ts_query_cursor_exec(cur.c, q->q, n.n);
		std::vector<Value> out;
		TSQueryMatch mt;
		while (ts_query_cursor_next_match(cur.c, &mt)) {
			if (!predsHold(*q, n.t, mt.pattern_index, mt.captures, mt.capture_count, fn, a.line, a.col))
				continue;
			auto *mh = new MatchH{mt.pattern_index, {}, q};
			for (uint16_t i = 0; i < mt.capture_count; i++)
				mh->caps.push_back(makeCap(q, n.t, mt.captures[i]));
			out.push_back(gMatch->make(mh));
		}
		if (ts_query_cursor_did_exceed_match_limit(cur.c))
			throw ValueError(fn + ": the query exceeded the match limit of tree-sitter (too many overlapping matches); narrow it or search a smaller range", a.line, a.col);
		return Value::List(out);
	});

	// ---------------- Capture, Match ----------------
	K.resource([](void *p) { delete static_cast<CapH *>(p); });
	K.ctor({}, "A Capture comes from Query.captures() or Match.captures().", [](Args &a) -> void * { throw TypeError("TreeSitter.Capture: use Query.captures(node)", a.line, a.col); });
	K.method("name", {}, "str", "The capture name, without @.", [](Args &a) { return Value::String(a.handle<CapH>()->name); });
	K.method("__to_string__", {}, "str", "Capture(name, text).", [](Args &a) { CapH &c = *a.handle<CapH>(); return Value::String("Capture(" + c.name + ", " + textOf(*c.t, c.n) + ")"); });
	K.method("index", {}, "int", "The index of the name in Query.capture_names().", [](Args &a) { return Value::Int(a.handle<CapH>()->index); });
	K.method("node", {}, "Node", "The captured node.", [](Args &a) { CapH &c = *a.handle<CapH>(); return nodeValue(c.t, c.n); });
	K.method("text", {}, "str", "The text of the captured node.", [](Args &a) { CapH &c = *a.handle<CapH>(); return Value::String(textOf(*c.t, c.n)); });

	M.resource([](void *p) { delete static_cast<MatchH *>(p); });
	M.ctor({}, "A Match comes from Query.matches().", [](Args &a) -> void * { throw TypeError("TreeSitter.Match: use Query.matches(node)", a.line, a.col); });
	M.method("pattern", {}, "int", "The index of the pattern that matched (0 for the first in the query text).", [](Args &a) { return Value::Int(a.handle<MatchH>()->pattern); });
	M.method("captures", {}, "list[Capture]", "The captures of the match.", [](Args &a) {
		std::vector<Value> out;
		for (const auto &c : a.handle<MatchH>()->caps)
			out.push_back(gCap->make(new CapH(c)));
		return Value::List(out);
	});
	auto capNames = [](MatchH &mh, const std::string &name, Args &a, const char *fn) {
		if (std::find(mh.q->names.begin(), mh.q->names.end(), name) == mh.q->names.end())
			throw KeyError(std::string("TreeSitter.Match.") + fn + ": the query has no capture '" + name + "'", a.line, a.col);
	};
	M.method("capture", {{"name", "str"}}, "Node | None", "The first node captured under name (without @), None when this match has none. KeyError for a name the query does not use.", [capNames](Args &a) {
		MatchH &mh = *a.handle<MatchH>();
		capNames(mh, a.s(0), a, "capture");
		for (const auto &c : mh.caps)
			if (c.name == a.s(0))
				return nodeValue(c.t, c.n);
		return Value::None();
	});
	M.method("has_capture", {{"name", "str"}}, "bool", "True when this match captured a node under name.", [capNames](Args &a) {
		MatchH &mh = *a.handle<MatchH>();
		capNames(mh, a.s(0), a, "has_capture");
		for (const auto &c : mh.caps)
			if (c.name == a.s(0))
				return Value::Bool(true);
		return Value::Bool(false);
	});
	M.method("require_capture", {{"name", "str"}}, "Node", "The first node captured under name; ValueError when this match has none.", [capNames](Args &a) {
		MatchH &mh = *a.handle<MatchH>();
		capNames(mh, a.s(0), a, "require_capture");
		for (const auto &c : mh.caps)
			if (c.name == a.s(0))
				return nodeValue(c.t, c.n);
		throw ValueError("TreeSitter.Match.require_capture: this match has no '" + a.s(0) + "' capture", a.line, a.col);
	});
	M.method("nodes", {{"name", "str"}}, "list[Node]", "All nodes captured under name (a quantified capture has several).", [capNames](Args &a) {
		MatchH &mh = *a.handle<MatchH>();
		capNames(mh, a.s(0), a, "nodes");
		std::vector<Value> out;
		for (const auto &c : mh.caps)
			if (c.name == a.s(0))
				out.push_back(nodeValue(c.t, c.n));
		return Value::List(out);
	});
	m.finish();
}
