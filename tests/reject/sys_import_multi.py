# expect-error: import of 'mmap' is not supported
import sys, mmap
print(len(sys.argv))
