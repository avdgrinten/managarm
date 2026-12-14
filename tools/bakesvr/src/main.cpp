#include <CLI/App.hpp>
#include <CLI/Formatter.hpp>
#include <CLI/Config.hpp>
#include <cerrno>
#include <cstring>
#include <elf.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <yaml-cpp/yaml.h>
#include <svrctl.bragi.hpp>

namespace fs = std::filesystem;

namespace {

// Search paths of mlibc's dynamic linker for libraries that are not found via the RUNPATH.
constexpr const char *defaultLibraryPaths[] = {"/lib", "/lib64", "/usr/lib", "/usr/lib64"};

std::vector<fs::path> roots;

[[noreturn]] void fail(const std::string &msg) {
	std::cerr << "bakesvr: " << msg << std::endl;
	exit(1);
}

struct HostFile {
	fs::path root;
	fs::path path;
};

// Maps a path on the target to the first root that contains it.
std::optional<HostFile> findOnHost(const std::string &path) {
	for(auto &root : roots) {
		auto hostPath = root / fs::path{path}.relative_path();
		std::error_code ec;
		if(fs::is_regular_file(hostPath, ec))
			return HostFile{root, hostPath};
	}
	return std::nullopt;
}

// Resolves symlinks in the directory part of a target path (e.g., /lib -> usr/lib),
// such that each library is only uploaded once. The file name itself is kept,
// since the dynamic linker opens libraries by their soname.
std::string canonicalizeDirectory(const std::string &path) {
	auto file = findOnHost(path);
	if(!file)
		return path;
	std::error_code ec;
	auto dir = fs::canonical(file->path.parent_path(), ec);
	if(ec)
		return path;
	auto root = fs::canonical(file->root, ec);
	if(ec)
		return path;
	auto rel = dir.lexically_relative(root);
	// Keep the path if the directory is not inside the root (e.g., due to an absolute symlink).
	if(rel.empty() || *rel.begin() == "..")
		return path;
	if(rel == ".")
		return "/" + fs::path{path}.filename().string();
	return (fs::path{"/"} / rel / fs::path{path}.filename()).string();
}

// Unstripped binaries are mostly debug info, so only fault in the pages that are parsed.
struct MappedFile {
	explicit MappedFile(const fs::path &path) {
		int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
		if(fd < 0)
			fail(path.string() + ": " + strerror(errno));
		struct stat st;
		if(fstat(fd, &st))
			fail(path.string() + ": " + strerror(errno));
		size_ = st.st_size;
		if(size_) {
			auto ptr = mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
			if(ptr == MAP_FAILED)
				fail(path.string() + ": " + strerror(errno));
			data_ = static_cast<const char *>(ptr);
		}
		close(fd);
	}

	MappedFile(const MappedFile &) = delete;
	MappedFile &operator=(const MappedFile &) = delete;

	~MappedFile() {
		if(data_)
			munmap(const_cast<char *>(data_), size_);
	}

	std::span<const char> view() const {
		return {data_, size_};
	}

private:
	const char *data_ = nullptr;
	size_t size_ = 0;
};

struct ElfDeps {
	std::optional<std::string> interpreter;
	std::vector<std::string> needed;
	std::vector<std::string> runpath;
};

ElfDeps readElfDeps(const fs::path &hostPath) {
	MappedFile file{hostPath};
	auto image = file.view();
	auto describe = hostPath.string();

	auto read = [&]<typename T>(T &out, size_t offset) {
		if(offset > image.size() || image.size() - offset < sizeof(T))
			fail(describe + ": Truncated ELF file");
		memcpy(&out, image.data() + offset, sizeof(T));
	};

	auto readString = [&](size_t offset) {
		if(offset >= image.size())
			fail(describe + ": String out of bounds");
		auto start = image.data() + offset;
		auto end = static_cast<const char *>(memchr(start, 0, image.size() - offset));
		if(!end)
			fail(describe + ": Unterminated string");
		return std::string(start, end - start);
	};

	Elf64_Ehdr ehdr;
	read(ehdr, 0);
	if(memcmp(ehdr.e_ident, ELFMAG, SELFMAG))
		fail(describe + ": Not an ELF file");
	if(ehdr.e_ident[EI_CLASS] != ELFCLASS64 || ehdr.e_ident[EI_DATA] != ELFDATA2LSB)
		fail(describe + ": Not a 64-bit little-endian ELF file");

	std::vector<Elf64_Phdr> phdrs(ehdr.e_phnum);
	for(size_t i = 0; i < phdrs.size(); i++)
		read(phdrs[i], ehdr.e_phoff + i * ehdr.e_phentsize);

	// The dynamic section refers to its string table by virtual address.
	auto vaddrToOffset = [&](Elf64_Addr vaddr) -> size_t {
		for(auto &phdr : phdrs) {
			if(phdr.p_type == PT_LOAD && vaddr >= phdr.p_vaddr
					&& vaddr - phdr.p_vaddr < phdr.p_filesz)
				return phdr.p_offset + (vaddr - phdr.p_vaddr);
		}
		fail(describe + ": Address is not backed by the file");
	};

	ElfDeps deps;
	std::vector<Elf64_Dyn> dynamic;
	for(auto &phdr : phdrs) {
		if(phdr.p_type == PT_INTERP) {
			deps.interpreter = readString(phdr.p_offset);
		}else if(phdr.p_type == PT_DYNAMIC) {
			for(size_t off = 0; off + sizeof(Elf64_Dyn) <= phdr.p_filesz; off += sizeof(Elf64_Dyn)) {
				Elf64_Dyn dyn;
				read(dyn, phdr.p_offset + off);
				if(dyn.d_tag == DT_NULL)
					break;
				dynamic.push_back(dyn);
			}
		}
	}

	std::optional<size_t> strtab;
	for(auto &dyn : dynamic) {
		if(dyn.d_tag == DT_STRTAB)
			strtab = vaddrToOffset(dyn.d_un.d_ptr);
	}
	if(dynamic.empty())
		return deps;
	if(!strtab)
		fail(describe + ": Dynamic section without string table");

	// Like mlibc, ignore DT_RPATH if DT_RUNPATH is present.
	std::optional<std::string> rpath, runpath;
	for(auto &dyn : dynamic) {
		if(dyn.d_tag == DT_NEEDED)
			deps.needed.push_back(readString(*strtab + dyn.d_un.d_val));
		else if(dyn.d_tag == DT_RPATH)
			rpath = readString(*strtab + dyn.d_un.d_val);
		else if(dyn.d_tag == DT_RUNPATH)
			runpath = readString(*strtab + dyn.d_un.d_val);
	}
	if(auto paths = runpath ? runpath : rpath; paths) {
		std::string_view rest{*paths};
		while(!rest.empty()) {
			auto colon = rest.find(':');
			deps.runpath.emplace_back(rest.substr(0, colon));
			rest = colon == std::string_view::npos ? "" : rest.substr(colon + 1);
		}
	}
	return deps;
}

// Resolves a DT_NEEDED entry the same way as mlibc's dynamic linker.
std::string resolveLibrary(const std::string &name, const std::string &origin,
		const std::vector<std::string> &runpath) {
	if(name.find('/') != std::string::npos) {
		if(!findOnHost(name))
			fail("Could not find " + name + " (needed by " + origin + ")");
		return name;
	}

	std::vector<std::string> candidates;
	for(auto &entry : runpath) {
		std::string dir = entry;
		if(dir.starts_with("$ORIGIN"))
			dir = fs::path{origin}.parent_path().string() + dir.substr(7);
		candidates.push_back((fs::path{dir} / name).lexically_normal().string());
	}
	for(auto dir : defaultLibraryPaths)
		candidates.push_back((fs::path{dir} / name).string());

	for(auto &candidate : candidates) {
		if(findOnHost(candidate))
			return canonicalizeDirectory(candidate);
	}
	fail("Could not find " + name + " (needed by " + origin + ")");
}

// Appends the executable, its interpreter and all libraries that it transitively needs.
void collectDependencies(const std::string &exec, std::vector<std::string> &files,
		std::set<std::string> &seen) {
	std::vector<std::string> worklist{exec};
	seen.insert(exec);

	// The dynamic linker is already loaded when libraries request it by name.
	std::set<std::string> interpreterNames;

	while(!worklist.empty()) {
		auto path = worklist.back();
		worklist.pop_back();
		files.push_back(path);

		auto hostPath = findOnHost(path);
		if(!hostPath)
			fail("Could not find " + path);
		auto deps = readElfDeps(hostPath->path);

		std::vector<std::string> next;
		if(deps.interpreter) {
			next.push_back(*deps.interpreter);
			interpreterNames.insert(fs::path{*deps.interpreter}.filename().string());
		}
		for(auto &name : deps.needed) {
			if(interpreterNames.contains(name))
				continue;
			next.push_back(resolveLibrary(name, path, deps.runpath));
		}

		// Push in reverse order such that dependencies are listed in the order they are found.
		for(auto it = next.rbegin(); it != next.rend(); ++it) {
			if(seen.insert(*it).second)
				worklist.push_back(*it);
		}
	}
}

std::string jsonString(const std::string &s) {
	std::string out = "\"";
	for(unsigned char c : s) {
		if(c == '"' || c == '\\') {
			out += '\\';
			out += c;
		}else if(c < 0x20) {
			char buf[7];
			snprintf(buf, sizeof(buf), "\\u%04x", c);
			out += buf;
		}else{
			out += c;
		}
	}
	return out + "\"";
}

std::string jsonList(const std::vector<std::string> &list) {
	std::string out = "[";
	for(size_t i = 0; i < list.size(); i++) {
		if(i)
			out += ", ";
		out += jsonString(list[i]);
	}
	return out + "]";
}

} // namespace

int main(int argc, char **argv) {
	std::string input{};
	std::string output{};
	std::string jsonOutput{};
	std::string root{};
	std::string sysroot{};

	CLI::App app{"bakesvr: generate info for runsvr"};
	app.add_option("input", input, "Path to the input file")->required();
	app.add_option("-o,--output", output, "Path to the output file")->required();
	app.add_option("--json", jsonOutput, "Also write the description as JSON to this path");
	app.add_option("--root", root, "Directory that the server is installed to; "
			"if given, the executable and its libraries are added to the files");
	app.add_option("--sysroot", sysroot, "System root that contains the server's dependencies");
	CLI11_PARSE(app, argc, argv);

	if(!sysroot.empty() && root.empty())
		fail("--sysroot requires --root");

	auto config = YAML::LoadFile(input);

	auto name = config["name"].as<std::string>();
	auto exec = config["exec"].as<std::string>();

	std::vector<std::string> files;
	std::set<std::string> seen;
	if(!root.empty()) {
		roots.push_back(root);
		if(!sysroot.empty())
			roots.push_back(sysroot);
		collectDependencies(exec, files, seen);
	}

	// Files that cannot be discovered from the ELF files (e.g., firmware).
	// These may be glob patterns, which are expanded at runtime.
	for(size_t i = 0; i < config["files"].size(); i++) {
		auto path = config["files"][i].as<std::string>();
		if(seen.insert(path).second)
			files.push_back(path);
	}

	std::vector<std::string> ownedTokens;
	for(size_t i = 0; i < config["owned_tokens"].size(); i++)
		ownedTokens.push_back(config["owned_tokens"][i].as<std::string>());

	managarm::svrctl::Description data{};
	data.set_name(name);
	data.set_exec(exec);
	for(auto &path : files) {
		managarm::svrctl::File f{};
		f.set_path(path);
		data.add_files(f);
	}
	for(auto &identifier : ownedTokens) {
		managarm::svrctl::Token token{};
		token.set_identifier(identifier);
		data.add_owned_tokens(token);
	}

	std::vector<char> buf(data.size_of_body());
	bragi::limited_writer wr{buf.data(), data.size_of_body()};
	auto sr = bragi::serializer{};
	data.encode_body(wr, sr);

	std::ofstream out{output, std::ios::binary};
	out.write(buf.data(), data.size_of_body());

	if(!jsonOutput.empty()) {
		std::ofstream json{jsonOutput};
		json << "{\n"
			<< "\t\"name\": " << jsonString(name) << ",\n"
			<< "\t\"exec\": " << jsonString(exec) << ",\n"
			<< "\t\"files\": " << jsonList(files) << ",\n"
			<< "\t\"owned_tokens\": " << jsonList(ownedTokens) << "\n"
			<< "}\n";
	}

	return 0;
}
