/* SPDX-License-Identifier: Apache-2.0 */

// nbi-build packages a bzImage kernel and an optional initrd into the NBI
// container format the Cisco Nexus 3172TQ's loader accepts.
//
// The format and the binary shim it patches into the kernel's startup_32 are
// adapted, with permission, from the same owner's separate nosaic-switch
// project (internal/imgbuild/nbi.go, Apache-2.0) -- this is a boot-image
// packaging format quirk of this specific hardware's loader, unrelated to
// Sonic-NOSaic's own SAI/SDK work, which stays independent of NOSaic.
package main

import (
	"bytes"
	"encoding/binary"
	"flag"
	"fmt"
	"os"
)

const (
	nbiMagic   = 0x1B031336
	nbiHdrLen  = 1024
	nbiSector  = 512
	nbiRdAddr  = 0x2000000
	nbiKernAt  = 0x100000
	nbiBootAt  = 0x94000
	nbiMaxSegs = 4
)

const nbiWrapperCmdline = "earlyprintk=serial,ttyS0,9600 nokaslr"

func nbiPad(n, a int) int { return (n + a - 1) / a * a }

func nbiSect(b []byte) []byte {
	out := make([]byte, nbiPad(len(b), nbiSector))
	copy(out, b)
	return out
}

func nbiShim(k []byte, cmdline string) ([]byte, error) {
	const padAt, padEnd = 0x12c, 0x200
	pm := (int(k[0x1f1]) + 1) * nbiSector

	prologue := []byte{0xfc, 0xfa, 0xb8, 0x18, 0x00, 0x00, 0x00}
	if !bytes.Equal(k[pm:pm+len(prologue)], prologue) {
		return nil, fmt.Errorf("startup_32 does not begin as expected (%x); the shim "+
			"relocates those bytes and must not split an instruction", k[pm:pm+len(prologue)])
	}
	for _, b := range k[pm+padAt : pm+padEnd] {
		if b != 0 {
			return nil, fmt.Errorf("the %#x..%#x padding before startup_64 is not free; "+
				"nowhere to put the shim", padAt, padEnd)
		}
	}

	setField := func(off, val uint32) []byte {
		b := []byte{0xc7, 0x86}
		b = binary.LittleEndian.AppendUint32(b, off)
		return binary.LittleEndian.AppendUint32(b, val)
	}

	shim := setField(0x1c0, 0)
	var cmd []byte
	if cmdline != "" {
		cmd = append([]byte(cmdline), 0)
		shim = append(shim, 0xe8, 0, 0, 0, 0, 0x58) // call .+0 ; pop %eax
		toStr := uint32(1 + 5 + 6 + len(prologue) + 5)
		shim = append(shim, 0x05)
		shim = binary.LittleEndian.AppendUint32(shim, toStr)
		shim = append(shim, 0x89, 0x86)
		shim = binary.LittleEndian.AppendUint32(shim, 0x228)
	}
	shim = append(shim, prologue...)
	back := padAt + len(shim) + 5
	shim = append(shim, 0xe9)
	shim = binary.LittleEndian.AppendUint32(shim, uint32(int32(len(prologue)-back)))
	shim = append(shim, cmd...)

	if padAt+len(shim) > padEnd {
		return nil, fmt.Errorf("the shim is %d bytes and does not fit in the %#x padding",
			len(shim), padEnd-padAt)
	}

	out := make([]byte, len(k))
	copy(out, k)
	copy(out[pm+padAt:], shim)
	jmp := []byte{0xe9}
	jmp = binary.LittleEndian.AppendUint32(jmp, uint32(int32(padAt-5)))
	for len(jmp) < len(prologue) {
		jmp = append(jmp, 0x90)
	}
	copy(out[pm:], jmp)
	return out, nil
}

type nbiSeg struct {
	vtag   byte
	load   uint32
	data   []byte
	memLen uint32
}

func buildNBI(kernel, initrd []byte, cmdline string) ([]byte, error) {
	if len(kernel) < 0x268 || kernel[0x1fe] != 0x55 || kernel[0x1ff] != 0xaa ||
		!bytes.Equal(kernel[0x202:0x206], []byte("HdrS")) {
		return nil, fmt.Errorf("not a bzImage (no 0xAA55 / \"HdrS\")")
	}
	initSize := binary.LittleEndian.Uint32(kernel[0x260:])

	full := cmdline
	if full != "" {
		full += " "
	}
	full += nbiWrapperCmdline

	k, err := nbiShim(kernel, full)
	if err != nil {
		return nil, err
	}

	segs := []nbiSeg{{17, nbiBootAt, k[:nbiSector], 0x400}}

	rmReserve := (int(k[0x1f1]) + 1) * nbiSector
	body := append(nbiSect(k[nbiSector:]), make([]byte, nbiPad(rmReserve+0x3000, nbiSector))...)
	memLen := uint32(nbiPad(len(body), nbiSector))
	if initSize > memLen {
		memLen = initSize
	}
	segs = append(segs, nbiSeg{20, nbiKernAt, body, memLen})

	if len(initrd) > 0 {
		rd := append(nbiSect(initrd), make([]byte, nbiSector)...)
		segs = append(segs, nbiSeg{21, nbiRdAddr, rd, uint32(nbiPad(len(rd), nbiSector))})
	}
	if len(segs) > nbiMaxSegs {
		return nil, fmt.Errorf("%d segments: the loader cannot parse more than %d",
			len(segs), nbiMaxSegs)
	}

	hdr := make([]byte, nbiHdrLen)
	binary.LittleEndian.PutUint32(hdr[0:], nbiMagic)
	hdr[4] = 0x54
	hdr[5] = 0x00
	binary.LittleEndian.PutUint16(hdr[6:], 0)
	binary.LittleEndian.PutUint32(hdr[8:], 0x94400000)
	binary.LittleEndian.PutUint32(hdr[12:], 0x92800000)
	copy(hdr[0x10:], "mknbi-linux-1.2-6")

	p := 0x24
	for i, s := range segs {
		hdr[p] = 0x04
		hdr[p+1] = s.vtag
		hdr[p+2] = 0
		if i == len(segs)-1 {
			hdr[p+3] = 0x04
		}
		binary.LittleEndian.PutUint32(hdr[p+4:], s.load)
		binary.LittleEndian.PutUint32(hdr[p+8:], uint32(len(s.data)))
		binary.LittleEndian.PutUint32(hdr[p+12:], s.memLen)
		p += 16
	}

	out := hdr
	for _, s := range segs {
		out = append(out, s.data...)
	}
	return out, nil
}

func main() {
	kernelPath := flag.String("kernel", "", "path to bzImage kernel")
	initrdPath := flag.String("initrd", "", "path to initrd (optional)")
	cmdline := flag.String("cmdline", "", "kernel command line")
	outPath := flag.String("out", "", "output NBI path")
	flag.Parse()

	if *kernelPath == "" || *outPath == "" {
		fmt.Fprintln(os.Stderr, "usage: nbi-build -kernel <bzImage> [-initrd <initrd>] [-cmdline <cmdline>] -out <out.nbi>")
		os.Exit(2)
	}

	kernel, err := os.ReadFile(*kernelPath)
	if err != nil {
		fmt.Fprintln(os.Stderr, "reading kernel:", err)
		os.Exit(1)
	}
	var initrd []byte
	if *initrdPath != "" {
		initrd, err = os.ReadFile(*initrdPath)
		if err != nil {
			fmt.Fprintln(os.Stderr, "reading initrd:", err)
			os.Exit(1)
		}
	}

	out, err := buildNBI(kernel, initrd, *cmdline)
	if err != nil {
		fmt.Fprintln(os.Stderr, "building NBI:", err)
		os.Exit(1)
	}

	if err := os.WriteFile(*outPath, out, 0o644); err != nil {
		fmt.Fprintln(os.Stderr, "writing NBI:", err)
		os.Exit(1)
	}
	fmt.Printf("wrote %s (%d bytes)\n", *outPath, len(out))
}
