# mysh - a Unix shell in C++

A small Unix shell written from scratch in C++17 (about 300 lines). It reads a command, splits it into tokens, creates child processes and runs them, the same basic loop that bash and zsh use.

I built it to understand what actually happens when you type a command in a terminal.

## Demo

![mysh demo run](docs/demo.png)

This is the output of a scripted 25-command test run (`./mysh < demo_commands.txt`) on Windows using MSYS2. Because the commands are fed from a file, they are not echoed, so each `mysh>` prompt is followed directly by that command's output.

## Features

- Runs any program (`ls`, `git status`, `g++ ...`)
- Built-ins: `cd`, `pwd`, `exit [code]`, `help`
- Redirection: `>`, `>>`, `<`
- Pipes, including several in a row: `cat words.txt | tr ' ' '\n' | sort | wc -l`
- Background jobs: `sleep 5 &`
- Quoted arguments: `echo "hello   world"`
- Error messages for bad input (unknown command, unterminated quote, missing file name, bad pipe)
- Ctrl+C handling with `sigaction` (tested on Linux)

## Build and run

`mysh` uses POSIX system calls (`fork`, `pipe`, `dup2`), so it needs a POSIX environment: Linux, macOS, WSL, or MSYS2 on Windows. It does not build with native Windows compilers.

```
g++ -std=c++17 -D_GNU_SOURCE -Wall -Wextra -o mysh mysh.cpp
./mysh
```

`-D_GNU_SOURCE` is needed on MSYS2, where strict `-std=c++17` mode hides the POSIX declarations (such as `struct sigaction`). On Linux it makes no difference.

## How it works

```
prompt -> read line -> tokenize -> parse -> run -> repeat
```

| Step | Function | What it does |
|------|----------|--------------|
| Tokenize | `tokenize()` | Splits the line into words and operators (`\|`, `<`, `>`, `>>`, `&`) |
| Parse | `parse()` | Builds a list of commands with their redirections |
| Built-ins | `runBuiltin()` | Runs `cd`, `pwd`, `exit`, `help` inside the shell itself |
| Run | `runPipeline()` | `fork()` per command, `pipe()` and `dup2()` to connect them, `execvp()` to run, `waitpid()` to wait |

Why `cd` is a built-in: a child process that changes directory does not change the directory of the shell (the parent).

## What I learned

- How processes work (`fork`, `exec`, `wait`)
- What system calls are and how programs talk to the OS
- What file descriptors are and how redirection and pipes use them
- Why POSIX code can fail to build on Windows and how MSYS2 solves it

## Ideas for next steps

- `$?` (exit status of the last command)
- Environment variables (`export NAME=value`, `$NAME`)
- Command history (GNU readline)
- Job control (`jobs`, `fg`, `bg`)
- `&&` and `||`
