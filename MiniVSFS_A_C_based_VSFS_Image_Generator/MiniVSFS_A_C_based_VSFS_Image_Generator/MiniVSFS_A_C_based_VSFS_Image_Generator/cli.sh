#!/bin/bash
MIN_SIZE_KIB=180
MAX_SIZE_KIB=4096
MIN_INODES=128
MAX_INODES=512
SIZE_KIB=""
INODES=""
IMAGE_NAME=""
FINAL_NAME=""
FILES=()
while (( "$#" )); do
  case "$1" in
    --size-kib)
      SIZE_KIB="$2"
      shift 2
      ;;
    --inodes)
      INODES="$2"
      shift 2
      ;;
    --image-name)
      IMAGE_NAME="$2"
      shift 2
      ;;
    --final-name)
      FINAL_NAME="$2"
      shift 2
      ;;
    --files)
      shift
      while [[ "$1" && ! "$1" =~ ^-- ]]; do
        FILES+=("$1")
        shift
      done
      ;;
    *)
      echo "Error: Invalid argument '$1'" >&2
      exit 1
      ;;
  esac
done
if [[ -z "$SIZE_KIB" || -z "$INODES" || -z "$IMAGE_NAME" || -z "$FINAL_NAME" || ${#FILES[@]} -eq 0 ]]; then
  echo "Usage: $0 --size-kib <size> --inodes <inodes> --image-name <name> --final-name <name> --files <file1> [<file2> ...]" >&2
  exit 1
fi
if ! [[ "$SIZE_KIB" =~ ^[0-9]+$ ]] || (( SIZE_KIB < MIN_SIZE_KIB )) || (( SIZE_KIB > MAX_SIZE_KIB )); then
  echo "Error: --size-kib must be an integer between $MIN_SIZE_KIB and $MAX_SIZE_KIB." >&2
  exit 1
fi
if (( SIZE_KIB % 4 != 0 )); then
  echo "Error: --size-kib must be a multiple of 4." >&2
  exit 1
fi
if ! [[ "$INODES" =~ ^[0-9]+$ ]] || (( INODES < MIN_INODES )) || (( INODES > MAX_INODES )); then
  echo "Error: --inodes must be an integer between $MIN_INODES and $MAX_INODES." >&2
  exit 1
fi
if [[ ${#FILES[@]} -ne $(echo "${FILES[@]}" | tr ' ' '\n' | sort -u | wc -l) ]]; then
  echo "Error: Cannot add the same file more than once in a single run." >&2
  exit 1
fi
if [ -f "$IMAGE_NAME" ] && [ "$IMAGE_NAME" != "$FINAL_NAME" ]; then
  echo "Error: The initial image file '$IMAGE_NAME' already exists. Please delete it or choose a different name." >&2
  exit 1
fi
if [ -f "$FINAL_NAME" ]; then
  echo "Error: The final output file '$FINAL_NAME' already exists. Please delete it or choose a different name." >&2
  exit 1
fi
echo "  Starting MiniVSFS image creation..."
rm -f "$IMAGE_NAME" "$FINAL_NAME"
echo "Building initial image '$IMAGE_NAME' with size=${SIZE_KIB}KiB and inodes=${INODES}..."
./mkfs_builder --image "$IMAGE_NAME" --size-kib "$SIZE_KIB" --inodes "$INODES"
if [ $? -ne 0 ]; then
  echo "  Error: mkfs_builder failed to create the image." >&2
  exit 1
fi
PREVIOUS_IMAGE="$IMAGE_NAME"
for file in "${FILES[@]}"; do
  CURRENT_OUTPUT="${file}_added_fs.img"
  echo "Adding file '$file' to '$PREVIOUS_IMAGE' and saving to '$CURRENT_OUTPUT'..."
  ./mkfs_adder --input "$PREVIOUS_IMAGE" --output "$CURRENT_OUTPUT" --file "$file"
  if [ $? -ne 0 ]; then
    echo "  Error: mkfs_adder failed to add file '$file'." >&2
    exit 1
  fi
  PREVIOUS_IMAGE="$CURRENT_OUTPUT"
done
mv "$PREVIOUS_IMAGE" "$FINAL_NAME"
echo "  All files added successfully. Final image saved as '$FINAL_NAME'."
echo -e "\n=== Final Report ==="
echo "Final image: $FINAL_NAME"
echo "Total size: ${SIZE_KIB}KiB"
echo "Total inodes: ${INODES}"
echo "Files added: ${#FILES[@]} file(s)"
echo "Files: ${FILES[*]}"

