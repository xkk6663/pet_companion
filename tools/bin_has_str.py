import sys

path = sys.argv[1]
needles = sys.argv[2:]
data = open(path, "rb").read()
for n in needles:
    print("%-40s %s" % (n, data.find(n.encode())))
