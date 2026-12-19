import type { Topology, Placement, FileEntry } from './types';

const base = '/api';

export async function getTopology(): Promise<Topology> {
  const r = await fetch(`${base}/topology`);
  if (!r.ok) throw new Error('topology failed');
  return r.json();
}

export async function getFiles(): Promise<FileEntry[]> {
  const r = await fetch(`${base}/files`);
  if (!r.ok) throw new Error('files failed');
  return r.json();
}

export async function uploadFile(file: File): Promise<Placement> {
  const fd = new FormData();
  fd.append('file', file);
  const r = await fetch(`${base}/upload`, { method: 'POST', body: fd });
  if (!r.ok) throw new Error((await r.json().catch(() => ({}))).error || 'upload failed');
  return r.json();
}

export async function getPlacement(name: string): Promise<Placement> {
  const r = await fetch(`${base}/files/${encodeURIComponent(name)}/placement`);
  if (!r.ok) throw new Error('placement failed');
  return r.json();
}

export async function deleteFile(name: string): Promise<void> {
  const r = await fetch(`${base}/files/${encodeURIComponent(name)}`, { method: 'DELETE' });
  if (!r.ok) throw new Error('delete failed');
}

export function downloadUrl(name: string): string {
  return `${base}/download/${encodeURIComponent(name)}`;
}
