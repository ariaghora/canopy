# expect-error: import of 'mmap' is not supported
import sys
import mmap
print(len(sys.argv))
