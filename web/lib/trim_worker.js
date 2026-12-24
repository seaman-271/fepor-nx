// SPDX-License-Identifier: GPL-2.0-or-later
// Runs trim.js away from the page, which would stand still for a few seconds otherwise.
import { trimCalls } from './trim.js';

self.onmessage = ({ data }) => {
  const read = new TextDecoder(), write = new TextEncoder();
  const code = new Map([...data].map(([name, bytes]) => [name, read.decode(bytes)]));
  self.postMessage(new Map([...trimCalls(code)].map(([name, text]) => [name, write.encode(text)])));
};
