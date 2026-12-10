set pagination off
set confirm off
handle SIGSEGV nostop noprint pass
handle SIGBUS nostop noprint pass
source port/wasm/debug/heapwalk.py
break w2c_sm64_OS_Terminate
commands
heapwalk
kill
quit
end
run --root build-wasm/root > /dev/null 2> /dev/null
