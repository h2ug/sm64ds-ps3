set pagination off
set confirm off
handle SIGSEGV nostop noprint pass
handle SIGBUS nostop noprint pass
break w2c_sm64_OS_Terminate
commands
set $m = (unsigned char *)g_inst.w2c_memory.data
printf "Heap_t @0x89b0060:\n"
x/12wx $m + 0x89b0060
set $h = *(unsigned *)($m + 0x89b0060 + 0x14)
printf "NNS head @0x%x:\n", $h
x/16wx $m + $h
kill
quit
end
run --root build-wasm/root > /dev/null 2> /dev/null
