"""Split live guest mappings without changing the backing of surviving ranges."""

def release(physical,addr,size):
    end=addr+size
    if addr<0 or size<=0 or (addr|size)&4095 or end>1<<64:
        raise ValueError("invalid physical release range")
    overlaps=[(a,n) for a,n in physical.items() if a<end and addr<a+n]
    cursor=addr
    for a,n in sorted(overlaps):
        if max(a,addr)!=cursor:raise ValueError("gap or overlap in physical release")
        cursor=min(a+n,end)
    if cursor!=end:raise ValueError("unmapped physical range")
    for a,n in sorted(overlaps):
        del physical[a]
        if a<addr:physical[a]=addr-a
        if a+n>end:physical[end]=a+n-end
