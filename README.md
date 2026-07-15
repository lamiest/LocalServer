# C HTML Chat Server with Groq LLM Chat

This is a plain C web server that serves HTML, CSS, JavaScript, chatlog APIs, WebSockets, uploads, and a Groq-powered LLM endpoint.

## New Groq endpoint

```text
POST /api/llm
```

JSON body:

```json
{
  "username": "anonymous",
  "system": "You are a helpful assistant.",
  "prompt": "Explain what this server does."
}
```

The endpoint:

1. Saves the user prompt to `data/chatlog.tsv` with source `llm-user`.
2. Calls Groq's Chat Completions API from the C backend.
3. Saves the assistant reply to `data/chatlog.tsv` with source `groq-llm`.
4. Broadcasts both messages to connected WebSocket clients.

## Important security note

Do not put your Groq API key in `static/app.js` or `templates/index.html`.
The browser can see those files. Keep the key as a server-side environment variable.

## Set your Groq API key

PowerShell:

```powershell
$env:GROQ_API_KEY = "gsk_your_key_here"
```

Command Prompt:

```bat
set GROQ_API_KEY=gsk_your_key_here
```

Linux/macOS shell:

```sh
export GROQ_API_KEY="gsk_your_key_here"
```

Optional model override:

```sh
export GROQ_MODEL="llama-3.3-70b-versatile"
```

If `GROQ_MODEL` is not set, the server uses:

```text
llama-3.3-70b-versatile
```

## Dependencies

The C server now uses libcurl for the HTTPS request to Groq.

### Windows with MSYS2 MinGW UCRT64

Open the MSYS2 UCRT64 terminal and install:

```sh
pacman -S mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-curl mingw-w64-ucrt-x86_64-pkgconf
```

Then open this folder in VS Code using the same environment, or make sure the UCRT64 `bin` folder is in your Windows PATH.

Run:

```powershell
.\run_windows.ps1
```

### Linux

Install GCC, pkg-config, and libcurl development files.

Debian/Ubuntu:

```sh
sudo apt install build-essential pkg-config libcurl4-openssl-dev
```

Arch Linux:

```sh
sudo pacman -S gcc pkgconf curl
```

Run:

```sh
./run_linux.sh
```

## Manual build

Linux:

```sh
mkdir -p build uploads data
gcc -std=c11 -O2 -Wall -Wextra main.c -o build/c_html_chat_server -pthread $(pkg-config --cflags --libs libcurl)
./build/c_html_chat_server
```

Windows MinGW:

```powershell
mkdir build
gcc -std=c11 -O2 main.c -o build\c_html_chat_server.exe -lcurl -lws2_32
.\build\c_html_chat_server.exe
```

CMake:

```sh
cmake -S . -B build
cmake --build build --config Release
```

Open:

```text
http://127.0.0.1:8000
```

## Current endpoints

```text
GET    /                         Main HTML page
GET    /static/app.js             JavaScript
GET    /static/styles.css         CSS
GET    /api/health                Health check
GET    /api/session               Cookie visit counter
POST   /api/contact               Contact form
POST   /api/upload                File upload
POST   /api/messages              Send chat message
POST   /api/messages/json         Send JSON chat message
POST   /api/llm                   Send prompt to Groq LLM
GET    /api/messages              Read chatlog
DELETE /api/messages/expired      Delete expired messages
DELETE /api/messages              Clear all messages
WS     /ws?username=NAME          WebSocket chat
```
