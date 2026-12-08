/* Spiral OS - release identity.
 *
 * Both the x86_64 kernel and the arm64 bring-up include this header, and the
 * Makefile reads SPIRAL_VERSION from it to name release images.  Keeping the
 * version here means an image can never be labelled with a different version
 * than the kernel it contains.
 */
#ifndef SPIRAL_VERSION_H
#define SPIRAL_VERSION_H

#define SPIRAL_NAME    "Spiral OS"
#define SPIRAL_VERSION "1.1.5"

#endif /* SPIRAL_VERSION_H */
