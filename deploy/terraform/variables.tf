variable "project" {
  description = "GCP project id to create the cluster in. Billing must be enabled."
  type        = string
}

variable "region" {
  description = "Region for the Artifact Registry repository."
  type        = string
  default     = "us-central1"
}

variable "zone" {
  description = "Zone for the cluster. Zonal, not regional: one control plane and one node is all this test needs."
  type        = string
  default     = "us-central1-a"
}

variable "machine_type" {
  description = "The single node runs the server and every agent (the agents' ledger is a hostPath, so they must share one node). 120 agents at 20m CPU each plus the server fit on 8 vCPUs."
  type        = string
  default     = "e2-standard-8"
}
