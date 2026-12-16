// Windows backend, included inside session_run's private namespace.
HANDLE writer = nullptr, reader = nullptr, process = nullptr, job = nullptr;

void release(HANDLE& handle) {
    if (handle && handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    handle = nullptr;
}

bool launch(std::vector<std::string>& args) {
    // Quote each argv entry according to the Windows C runtime rules.
    std::wstring command;
    for (const auto& arg : args) {
        int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, arg.c_str(), -1, nullptr, 0);
        if (!length) return false;
        std::wstring word(static_cast<size_t>(length), 0);
        MultiByteToWideChar(CP_UTF8, 0, arg.c_str(), -1, word.data(), length);
        word.pop_back();
        if (!command.empty()) command += L' ';
        command += L'"';
        size_t slashes = 0;
        for (wchar_t c : word) {
            if (c == L'\\') {
                ++slashes;
                continue;
            }
            command.append(c == L'"' ? 2 * slashes + 1 : slashes, L'\\');
            slashes = 0;
            command += c;
        }
        command.append(2 * slashes, L'\\');
        command += L'"';
    }

    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    PROCESS_INFORMATION pi{};
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    DWORD mode = PIPE_NOWAIT;
    job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    bool ok = job && SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))
        && CreatePipe(&si.hStdInput, &writer, &sa, 65536)
        && SetHandleInformation(writer, HANDLE_FLAG_INHERIT, 0)
        && SetNamedPipeHandleState(writer, &mode, nullptr, nullptr)
        && CreatePipe(&reader, &si.hStdOutput, &sa, 65536)
        && SetHandleInformation(reader, HANDLE_FLAG_INHERIT, 0)
        && DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_ERROR_HANDLE), GetCurrentProcess(),
                           &si.hStdError, 0, TRUE, DUPLICATE_SAME_ACCESS)
        && CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                          CREATE_SUSPENDED | CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &si, &pi)
        && AssignProcessToJobObject(job, pi.hProcess)
        && ResumeThread(pi.hThread) != static_cast<DWORD>(-1);
    release(si.hStdInput);
    release(si.hStdOutput);
    release(si.hStdError);
    release(pi.hThread);
    if (!ok) {
        if (pi.hProcess) TerminateProcess(pi.hProcess, 1);
        release(pi.hProcess);
        release(job);
        release(reader);
        release(writer);
        return false;
    }
    process = pi.hProcess;
    return true;
}

int read_output(char* buf, int size) {
    DWORD available = 0, n = 0;
    if (!PeekNamedPipe(reader, nullptr, 0, nullptr, &available, nullptr)) return 0;
    if (!available) return -1;
    if (!ReadFile(reader, buf, static_cast<DWORD>(size), &n, nullptr)) return 0;
    return static_cast<int>(n);
}

bool input_open() { return writer != nullptr; }

void flush_input() {
    DWORD n = 0;
    if (WriteFile(writer, pending.data(), static_cast<DWORD>(pending.size()), &n, nullptr)) {
        pending.erase(0, n);
    } else if (GetLastError() != ERROR_NO_DATA) {
        release(writer);
        pending.clear();
    }
}

bool finish(int& code) {
    if (cancelled) TerminateJobObject(job, 1);
    if (WaitForSingleObject(process, cancelled ? INFINITE : 0) != WAIT_OBJECT_0) return false;
    DWORD status = 0;
    if (GetExitCodeProcess(process, &status)) code = static_cast<int>(status);
    release(process);
    release(job);
    release(reader);
    release(writer);
    return true;
}
