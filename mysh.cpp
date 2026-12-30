// mysh.cpp - a small Unix shell written in C++17
//
// Features: running programs, built-ins (cd, pwd, exit, help),
// redirection (<, >, >>), pipes (|), background jobs (&), Ctrl+C handling,
// and quoted arguments ('...' and "...").
//
// Build:  g++ -std=c++17 -Wall -Wextra -o mysh mysh.cpp
// Needs Linux, macOS or WSL (fork/pipe/dup2 do not exist on native Windows).

#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace std;

// ---------------------------------------------------------------------------
// Step 1: Tokenizing - split "ls -l | grep 'my file'" into pieces
// ---------------------------------------------------------------------------

struct Token {
    string text;
    bool isOp;  // true for | < > >> &   (a quoted ">" is NOT an operator)
};

static bool tokenize(const string& line, vector<Token>& out, string& err) {
    const string opChars = "|<>&";
    size_t i = 0, n = line.size();
    while (i < n) {
        char c = line[i];
        if (isspace(static_cast<unsigned char>(c))) { i++; continue; }

        if (opChars.find(c) != string::npos) {
            if (c == '>' && i + 1 < n && line[i + 1] == '>') {
                out.push_back({">>", true});
                i += 2;
            } else {
                out.push_back({string(1, c), true});
                i++;
            }
            continue;
        }

        // A normal word. Quotes are removed, and spaces inside them are kept.
        string word;
        while (i < n && !isspace(static_cast<unsigned char>(line[i])) &&
               opChars.find(line[i]) == string::npos) {
            if (line[i] == '\'' || line[i] == '"') {
                char quote = line[i++];
                while (i < n && line[i] != quote) word += line[i++];
                if (i >= n) { err = "unterminated quote"; return false; }
                i++;  // skip the closing quote
            } else {
                word += line[i++];
            }
        }
        out.push_back({word, false});
    }
    return true;
}

// ---------------------------------------------------------------------------
// Step 2: Parsing - turn tokens into commands joined by pipes
// ---------------------------------------------------------------------------

struct Command {
    vector<string> args;  // args[0] is the program name
    string inFile;             // from  < file
    string outFile;            // from  > file  or  >> file
    bool append = false;
};

struct Pipeline {
    vector<Command> cmds;  // one per "|" separated part
    bool background = false;    // trailing &
};

static bool parse(const vector<Token>& toks, Pipeline& p, string& err) {
    Command cur;
    for (size_t i = 0; i < toks.size(); ++i) {
        const Token& t = toks[i];
        if (!t.isOp) { cur.args.push_back(t.text); continue; }

        if (t.text == "|") {
            if (cur.args.empty()) { err = "syntax error near '|'"; return false; }
            p.cmds.push_back(cur);
            cur = Command();
        } else if (t.text == "<" || t.text == ">" || t.text == ">>") {
            if (i + 1 >= toks.size() || toks[i + 1].isOp) {
                err = "expected a file name after '" + t.text + "'";
                return false;
            }
            const string& file = toks[++i].text;
            if (t.text == "<") {
                cur.inFile = file;
            } else {
                cur.outFile = file;
                cur.append = (t.text == ">>");
            }
        } else if (t.text == "&") {
            if (i != toks.size() - 1) { err = "'&' must be at the end of the line"; return false; }
            p.background = true;
        }
    }

    if (cur.args.empty()) {
        if (!p.cmds.empty()) { err = "expected a command after '|'"; return false; }
        if (p.background)    { err = "syntax error near '&'"; return false; }
        return true;  // empty line: nothing to run
    }
    p.cmds.push_back(cur);
    return true;
}

// ---------------------------------------------------------------------------
// Step 3: Built-in commands - these run inside the shell itself.
// "cd" must be built in: a child process changing directory would not
// change the directory of the shell (the parent).
// ---------------------------------------------------------------------------

static bool runBuiltin(const Command& c) {
    const string& name = c.args[0];

    if (name == "exit") {
        int code = c.args.size() > 1 ? atoi(c.args[1].c_str()) : 0;
        exit(code);
    }
    if (name == "cd") {
        const char* dir = c.args.size() > 1 ? c.args[1].c_str() : getenv("HOME");
        if (!dir) cerr << "cd: HOME is not set\n";
        else if (chdir(dir) != 0) cerr << "cd: " << dir << ": " << strerror(errno) << "\n";
        return true;
    }
    if (name == "pwd") {
        char buf[4096];
        if (getcwd(buf, sizeof buf)) cout << buf << "\n";
        else cerr << "pwd: " << strerror(errno) << "\n";
        return true;
    }
    if (name == "help") {
        cout << "mysh built-ins: cd [dir], pwd, exit [code], help\n"
                     "Supports: cmd > file, cmd >> file, cmd < file, a | b | c, cmd &\n";
        return true;
    }
    return false;  // not a built-in
}

// ---------------------------------------------------------------------------
// Step 4: Running a pipeline with fork / pipe / dup2 / execvp / waitpid
// ---------------------------------------------------------------------------

static volatile sig_atomic_t g_sigint = 0;
static void onSigint(int) { g_sigint = 1; }

static void runPipeline(Pipeline& p) {
    const size_t n = p.cmds.size();

    // A pipeline of n commands needs n-1 pipes. Each pipe is 2 file
    // descriptors: [read end, write end].
    vector<int> fds(n > 1 ? 2 * (n - 1) : 0, -1);
    for (size_t i = 0; i + 1 < n; ++i) {
        if (pipe(&fds[2 * i]) == -1) {
            perror("pipe");
            for (int fd : fds) if (fd >= 0) close(fd);
            return;
        }
    }

    vector<pid_t> pids;
    for (size_t i = 0; i < n; ++i) {
        pid_t pid = fork();
        if (pid < 0) { perror("fork"); break; }

        if (pid == 0) {
            // ---- child process ----
            signal(SIGINT, SIG_DFL);                 // Ctrl+C should kill the child
            if (p.background) setpgid(0, 0);         // own group: Ctrl+C won't hit it

            // Connect to neighbours in the pipeline.
            if (i > 0)     dup2(fds[2 * (i - 1)], STDIN_FILENO);
            if (i + 1 < n) dup2(fds[2 * i + 1], STDOUT_FILENO);
            // After dup2, the original pipe fds are no longer needed. If any
            // stay open, readers never see end-of-file and the pipeline hangs.
            for (int fd : fds) close(fd);

            Command& c = p.cmds[i];

            if (!c.inFile.empty()) {
                int fd = open(c.inFile.c_str(), O_RDONLY);
                if (fd < 0) { cerr << "mysh: " << c.inFile << ": " << strerror(errno) << "\n"; _exit(1); }
                dup2(fd, STDIN_FILENO);
                close(fd);
            } else if (p.background && i == 0) {
                int fd = open("/dev/null", O_RDONLY);  // background jobs must not read the keyboard
                if (fd >= 0) { dup2(fd, STDIN_FILENO); close(fd); }
            }

            if (!c.outFile.empty()) {
                int flags = O_WRONLY | O_CREAT | (c.append ? O_APPEND : O_TRUNC);
                int fd = open(c.outFile.c_str(), flags, 0644);
                if (fd < 0) { cerr << "mysh: " << c.outFile << ": " << strerror(errno) << "\n"; _exit(1); }
                dup2(fd, STDOUT_FILENO);
                close(fd);
            }

            // Run built-ins inside a pipeline too (e.g. "pwd | cat").
            if (runBuiltin(c)) { cout.flush(); _exit(0); }

            vector<char*> argv;
            for (string& a : c.args) argv.push_back(&a[0]);
            argv.push_back(nullptr);

            execvp(argv[0], argv.data());
            // execvp only returns if it failed.
            if (errno == ENOENT) cerr << "mysh: " << c.args[0] << ": command not found\n";
            else cerr << "mysh: " << c.args[0] << ": " << strerror(errno) << "\n";
            _exit(127);
        }

        pids.push_back(pid);
    }

    // ---- parent process ----
    // The parent must close its copies of the pipe ends too.
    for (int fd : fds) close(fd);

    if (p.background) {
        if (!pids.empty()) cout << "[background] pid " << pids.back() << "\n";
        return;
    }

    for (pid_t pid : pids) {
        int status = 0;
        // Ctrl+C interrupts waitpid with EINTR, so retry.
        while (waitpid(pid, &status, 0) == -1 && errno == EINTR) {}
        if (WIFSIGNALED(status) && WTERMSIG(status) == SIGINT) cout << "\n";
    }
}

// Collect finished background jobs so they don't stay around as zombies.
static void reapBackgroundJobs() {
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0)
        cout << "[done] pid " << pid << "\n";
}

// ---------------------------------------------------------------------------
// The main loop: prompt -> read -> tokenize -> parse -> run -> repeat
// ---------------------------------------------------------------------------

int main() {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = onSigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // no SA_RESTART, so Ctrl+C interrupts a blocked read
    sigaction(SIGINT, &sa, nullptr);

    string line;
    while (true) {
        reapBackgroundJobs();
        cout << "mysh> " << flush;

        if (!getline(cin, line)) {
            if (g_sigint) {                       // Ctrl+C at the prompt: just redraw it
                g_sigint = 0;
                cin.clear();
                clearerr(stdin);
                cout << "\n";
                continue;
            }
            cout << "\nexit\n";               // Ctrl+D or end of input
            break;
        }
        g_sigint = 0;

        vector<Token> tokens;
        string err;
        if (!tokenize(line, tokens, err)) { cerr << "mysh: " << err << "\n"; continue; }

        Pipeline pipeline;
        if (!parse(tokens, pipeline, err)) { cerr << "mysh: " << err << "\n"; continue; }
        if (pipeline.cmds.empty()) continue;

        // A lone built-in runs in the shell itself (so "cd" really works).
        if (pipeline.cmds.size() == 1 && !pipeline.background &&
            pipeline.cmds[0].inFile.empty() && pipeline.cmds[0].outFile.empty() &&
            runBuiltin(pipeline.cmds[0])) {
            continue;
        }

        runPipeline(pipeline);
        g_sigint = 0;
    }
    return 0;
}
