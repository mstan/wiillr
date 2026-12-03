# SPDX-License-Identifier: MIT
"""Bounded decoding of Nintendo LZ10/LZ11 original program containers."""
def decompress(data:bytes)->bytes:
    if len(data)<4 or data[0] not in (0x10,0x11):raise ValueError('Unsupported original program compression')
    kind=data[0];size=int.from_bytes(data[1:4],'little');position=4
    if size==0:
        if len(data)<8:raise ValueError('Truncated original program size')
        size=int.from_bytes(data[4:8],'little');position=8
    if not 0<size<=64*1024*1024:raise ValueError('Original program size exceeds Wii RAM')
    output=bytearray()
    def take():
        nonlocal position
        if position>=len(data):raise ValueError('Truncated compressed original program')
        value=data[position];position+=1;return value
    while len(output)<size:
        flags=take()
        for bit in range(7,-1,-1):
            if len(output)==size:break
            if not(flags&(1<<bit)):output.append(take());continue
            first=take();second=take();prefix=first>>4
            if kind==0x10:length=prefix+3;distance=((first&15)<<8)|second
            elif prefix==0:
                length=((first&15)<<4)+(second>>4)+0x11
                distance=((second&15)<<8)|take()
            elif prefix==1:
                third=take();fourth=take()
                length=((first&15)<<12)+(second<<4)+(third>>4)+0x111
                distance=((third&15)<<8)|fourth
            else:length=prefix+1;distance=((first&15)<<8)|second
            distance+=1
            if distance>len(output) or length>size-len(output):raise ValueError('Invalid original program back-reference')
            for _ in range(length):output.append(output[-distance])
    return bytes(output)
