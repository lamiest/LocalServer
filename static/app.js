function showJson(elementId, data) {
    document.getElementById(elementId).textContent = JSON.stringify(data, null, 2);
}

function formatTime(seconds) {
    return new Date(seconds * 1000).toLocaleString();
}

function renderMessages(messages) {
    const box = document.getElementById("chatMessages");
    if (!messages || messages.length === 0) {
        box.innerHTML = "<p class='empty-chat'>No messages yet.</p>";
        return;
    }
    box.innerHTML = "";
    for (const message of messages) {
        const item = document.createElement("div");
        item.className = "chat-message";
        const meta = document.createElement("div");
        meta.className = "chat-meta";
        meta.textContent = `${message.username} | ${message.source} | ${formatTime(message.created_at)}`;
        const body = document.createElement("div");
        body.className = "chat-body";
        body.textContent = message.body;
        const expires = document.createElement("div");
        expires.className = "chat-expiry";
        expires.textContent = `Expires: ${formatTime(message.expires_at)}`;
        item.appendChild(meta);
        item.appendChild(body);
        item.appendChild(expires);
        box.appendChild(item);
    }
    box.scrollTop = box.scrollHeight;
}

async function loadMessages() {
    const response = await fetch("/api/messages?limit=50");
    const data = await response.json();
    renderMessages(data.messages);
    return data;
}

document.getElementById("healthButton").addEventListener("click", async () => {
    const response = await fetch("/api/health");
    const data = await response.json();
    showJson("healthOutput", data);
});

document.getElementById("sessionButton").addEventListener("click", async () => {
    const response = await fetch("/api/session");
    const data = await response.json();
    showJson("sessionOutput", data);
});

document.getElementById("contactForm").addEventListener("submit", async (event) => {
    event.preventDefault();
    const formData = new URLSearchParams(new FormData(event.target));
    const response = await fetch("/api/contact", {
        method: "POST",
        headers: { "Content-Type": "application/x-www-form-urlencoded" },
        body: formData,
    });
    const data = await response.json();
    showJson("contactOutput", data);
});

document.getElementById("uploadForm").addEventListener("submit", async (event) => {
    event.preventDefault();

    const formData = new FormData(event.target);

    const response = await fetch("/api/upload", {
        method: "POST",
        body: formData,
    });

    const data = await response.json();
    showJson("uploadOutput", data);
});

document.getElementById("messageForm").addEventListener("submit", async (event) => {
    event.preventDefault();
    const formData = new URLSearchParams(new FormData(event.target));
    const response = await fetch("/api/messages", {
        method: "POST",
        headers: { "Content-Type": "application/x-www-form-urlencoded" },
        body: formData,
    });
    const data = await response.json();
    showJson("messageOutput", data);
    if (response.ok) {
        document.getElementById("chatMessage").value = "";
        await loadMessages();
    }
});


document.getElementById("llmForm").addEventListener("submit", async (event) => {
    event.preventDefault();

    const button = document.getElementById("llmButton");
    const answerBox = document.getElementById("llmAnswer");
    const username = document.getElementById("llmUsername").value || "anonymous";
    const system = document.getElementById("llmSystem").value || "";
    const prompt = document.getElementById("llmPrompt").value.trim();

    if (!prompt) {
        answerBox.textContent = "Type a prompt first.";
        return;
    }

    button.disabled = true;
    button.textContent = "Thinking...";
    answerBox.textContent = "Groq is generating a reply...";

    try {
        const response = await fetch("/api/llm", {
            method: "POST",
            headers: { "Content-Type": "application/json" },
            body: JSON.stringify({ username, system, prompt }),
        });

        const data = await response.json();
        showJson("llmOutput", data);

        if (response.ok && data.reply) {
            answerBox.textContent = data.reply;
            document.getElementById("llmPrompt").value = "";
        } else {
            answerBox.textContent = data.detail || data.error || "The LLM request failed.";
        }

        await loadMessages();
    } catch (error) {
        answerBox.textContent = `Request failed: ${error}`;
    } finally {
        button.disabled = false;
        button.textContent = "Ask Groq";
    }
});

document.getElementById("refreshMessagesButton").addEventListener("click", async () => {
    const data = await loadMessages();
    showJson("messageOutput", data);
});

document.getElementById("clearMessagesButton").addEventListener("click", async () => {
    const response = await fetch("/api/messages", { method: "DELETE" });
    const data = await response.json();
    showJson("messageOutput", data);
    await loadMessages();
});

let socket = null;

function logWebSocket(text) {
    const output = document.getElementById("wsOutput");
    output.textContent += text + "\n";
    output.scrollTop = output.scrollHeight;
}

function connectWebSocket() {
    if (socket && socket.readyState === WebSocket.OPEN) {
        logWebSocket("WebSocket is already connected.");
        return;
    }
    const protocol = location.protocol === "https:" ? "wss" : "ws";
    const username = encodeURIComponent(document.getElementById("wsUsername").value || "websocket-user");
    socket = new WebSocket(`${protocol}://${location.host}/ws?username=${username}`);
    socket.addEventListener("open", () => logWebSocket("WebSocket opened."));
    socket.addEventListener("message", async (event) => {
        let data;
        try {
            data = JSON.parse(event.data);
        } catch {
            logWebSocket(event.data);
            return;
        }
        logWebSocket(JSON.stringify(data, null, 2));
        if (data.type === "history") renderMessages(data.messages);
        if (data.type === "message" || data.type === "chat_cleared") await loadMessages();
    });
    socket.addEventListener("close", () => logWebSocket("WebSocket closed."));
    socket.addEventListener("error", () => logWebSocket("WebSocket error."));
}

function disconnectWebSocket() {
    if (socket) {
        socket.close();
        socket = null;
    }
}

document.getElementById("connectWsButton").addEventListener("click", connectWebSocket);
document.getElementById("disconnectWsButton").addEventListener("click", disconnectWebSocket);

document.getElementById("wsButton").addEventListener("click", () => {
    const input = document.getElementById("wsInput");
    const message = input.value.trim();
    if (!message) {
        logWebSocket("Cannot send an empty WebSocket message.");
        return;
    }
    if (!socket || socket.readyState !== WebSocket.OPEN) {
        logWebSocket("WebSocket is not connected. Click Connect WebSocket first.");
        return;
    }
    socket.send(message);
    input.value = "";
});

loadMessages();
connectWebSocket();
