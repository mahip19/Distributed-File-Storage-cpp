export interface NodeRef {
  addr: string;
  role: 'primary' | 'replica';
  pos: number;
  angle01: number;
}

export interface ChunkPlacement {
  index: number;
  hash: string;
  size: number;
  pos: number;
  angle01: number;
  nodes: NodeRef[];
}

export interface Placement {
  filename: string;
  cid: string;
  fileSize: number;
  chunkSize: number;
  totalChunks: number;
  timings?: { chunkUploadMs: number; metadataUploadMs: number; totalMs: number };
  chunks: ChunkPlacement[];
}

export interface StorageNodeInfo {
  addr: string;
  pos: number;
  angle01: number;
  alive: boolean;
}

export interface MetadataNodeInfo {
  addr: string;
  role: string;
  alive: boolean;
}

export interface Topology {
  replicationFactor: number;
  chunkSize: number;
  storage: StorageNodeInfo[];
  metadata: MetadataNodeInfo[];
}

export interface FileEntry {
  filename: string;
  fileSize: number;
  totalChunks: number;
  rootHash: string;
}
