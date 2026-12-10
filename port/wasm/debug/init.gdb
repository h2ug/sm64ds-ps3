set pagination off
set confirm off
handle SIGSEGV nostop noprint pass
handle SIGBUS nostop noprint pass
set $n = 0
break w2c_sm64_dScDSMT_c0x3A0x3AInitResources0x280x29
commands
silent
set $n = $n + 1
if $n <= 3
  printf "--- InitResources call %d, this=0x%x\n", $n, $esi
  bt 9
end
continue
end
break w2c_sm64_OS_Terminate
commands
printf "InitResources was called %d times before OS_Terminate\n", $n
kill
quit
end
run --root build-wasm/root > /dev/null 2> /dev/null
