#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/regmap.h>
#include <linux/gpio.h>
#include <linux/kobject.h>
#include <linux/sysfs.h>
#include <linux/printk.h>

#include <linux/miscdevice.h>
#include <linux/kernel.h>
#include <linux/major.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/stat.h>
#include <linux/init.h>
#include <linux/device.h>
#include <linux/tty.h>
#include <linux/kmod.h>
#include <linux/gfp.h>
#include <linux/module.h>
#include <linux/kthread.h>
#include <linux/firmware.h>
#include <linux/slab.h>
#include <linux/interrupt.h>
#include <linux/crc8.h>

#define UPGRADE  1
#define NOT_UPGRADE  0
#define FW_FILE "LT1802.bin"
#define LT1802_PAGE_SIZE 32
#define FW_24K_SIZE  24*1024  //24kb

static struct task_struct *kthread_obj;
int irq;
const struct firmware *fw=NULL;
u8 Fw_Crc_Value;


struct lt1802 {
    struct device *dev;
	struct mutex ocm_lock;
	struct gpio_desc *reset_gpio;
    struct gpio_desc *power_gpio;
	struct gpio_desc *interrupt_gpio;
	struct i2c_client *trans_i2c;
	struct regmap *chip_regmap;
	u64 version;
	
};


typedef struct
{
    u8 Width;
    u32  Poly;
    u32  CrcInit;
    u32  XorOut;
    bool RefIn;
    bool RefOut;
}CrcInfoTypeS;




static unsigned int BitsReverse(u32 inVal, u8 bits)
{
    u32 outVal = 0;
    u8 i;

    for(i=0; i<bits; i++)
    {
        if(inVal & (1 << i)) outVal |= 1 << (bits - 1 - i);
    }

    return outVal;
}


static unsigned int GetCRC(CrcInfoTypeS type, const  u8 *buf, u32 bufLen)
{
    u8 width  = type.Width;
    u32  poly   = type.Poly;
    u32  crc    = type.CrcInit;
    u32  xorout = type.XorOut;
    bool refin  = type.RefIn;
    bool refout = type.RefOut;
    u8 n;
    u32  bits;
    u32  data;
    u8 i;

    n    =  (width < 8) ? 0 : (width-8);
    crc  =  (width < 8) ? (crc<<(8-width)) : crc;
    bits =  (width < 8) ? 0x80 : (1 << (width-1));
    poly =  (width < 8) ? (poly<<(8-width)) : poly;
    while(bufLen--)
    {
        data = *(buf++);
        if(refin == true)
            data = BitsReverse(data, 8);
        crc ^= (data << n);
        for(i=0; i<8; i++)
        {
            if(crc & bits)
            {
                crc = (crc << 1) ^ poly;
            }
            else
            {
                crc = crc << 1;
            }
        }
    }
    crc = (width<8) ? (crc>>(8-width)) : crc;
    if(refout == true)
        crc = BitsReverse(crc, width);
    crc ^= xorout;

    return (crc & ((2<<(width-1)) - 1));
}


static u8 calculate_crc(const u8 *upgradeData, u32 len)
{

    CrcInfoTypeS type =
    {
        .Width = 8,
        .Poly  = 0x31,
        .CrcInit = 0,
        .XorOut = 0,
        .RefOut = false,
        .RefIn = false,
    };
    u32 crc_size = FW_24K_SIZE - 1;
    u8 default_val = 0xFF;

    type.CrcInit = GetCRC(type, upgradeData, len);

    crc_size -= len;
    while(crc_size--)
    {
        type.CrcInit = GetCRC(type, &default_val, 1);
    }
    return type.CrcInit;
}


static int write_i2c_byte(struct lt1802 *lt1802, u8 addr,u8 val)
{
	int ret = 0;
	
	ret = regmap_write(lt1802->chip_regmap, addr, val);
	if (ret < 0) {
		dev_err(lt1802->dev, "regmap_write error: i2c addr=0x%02x, reg addr=0x%02x, error=%d",
			lt1802->trans_i2c->addr, addr,ret);
		return ret;
	}
		
	return 0;
}

static int read_i2c_byte(struct lt1802 *lt1802, u8 addr)
{
	int ret = 0;
	unsigned int val = 0;
	
	ret = regmap_read(lt1802->chip_regmap, addr, &val);
	if (ret < 0) {
		dev_err(lt1802->dev, "regmap_read error: i2c addr=0x%02x, reg addr=0x%02x, error=%d",
		lt1802->trans_i2c->addr, addr, ret);
		
		return ret;
	}
	
    return (u8)val;
}



static void lt1802_power_on(struct lt1802 *lt1802)
{
	gpiod_set_value_cansleep(lt1802->power_gpio,1);
	usleep_range(5000, 6000); //delay 5ms
}


static void lt1802_reset(struct lt1802 *lt1802)
{
	gpiod_set_value_cansleep(lt1802->reset_gpio,1);
	usleep_range(5000, 6000); 
	gpiod_set_value_cansleep(lt1802->reset_gpio,0);
	usleep_range(5000, 6000); 
	gpiod_set_value_cansleep(lt1802->reset_gpio,1);
	usleep_range(5000, 6000); 
    dev_info(lt1802->dev, "reset chip");

}
static void lt1802_chipid(struct lt1802 *lt1802)
{
	write_i2c_byte(lt1802, 0xff, 0x81);
	dev_info(lt1802->dev,"chip id:0x%02x%02x%02x\n",
		read_i2c_byte(lt1802, 0x00), read_i2c_byte(lt1802, 0x01),
		read_i2c_byte(lt1802, 0x02));
}

static u64 lt1802_read_version(struct lt1802 *lt1802)
{
	u64 version=0;

	write_i2c_byte(lt1802, 0xff, 0x80);	
	version = version << 8 | read_i2c_byte(lt1802, 0xD0);
	version = version << 8 | read_i2c_byte(lt1802, 0xD1);
	version = version << 8 | read_i2c_byte(lt1802, 0xD2);
	version = version << 8 | read_i2c_byte(lt1802, 0xD3);
	version = version << 8 | read_i2c_byte(lt1802, 0xD4);
	version = version << 8 | read_i2c_byte(lt1802, 0xD5);

	return version;

}

static void lt1802_config_parameter(struct lt1802 *lt1802)
{
    write_i2c_byte(lt1802, 0xff, 0x80);
    write_i2c_byte(lt1802, 0xEE, 0x01);
	
	write_i2c_byte(lt1802, 0xff, 0x81); //fifo rst
	write_i2c_byte(lt1802, 0x08, 0x2e);
	write_i2c_byte(lt1802, 0x08, 0xEE);

	write_i2c_byte(lt1802, 0xff, 0x80);
	write_i2c_byte(lt1802, 0x5E, 0xC0);
	write_i2c_byte(lt1802, 0x58, 0x00);
	write_i2c_byte(lt1802, 0x59, 0x50);
	write_i2c_byte(lt1802, 0x5A, 0x10);
	write_i2c_byte(lt1802, 0x5A, 0x00);
	write_i2c_byte(lt1802, 0x58, 0x21);
}



static void lt1802_i2c_enable(struct lt1802 *lt1802)
{  
   write_i2c_byte(lt1802, 0xff, 0x80);
   write_i2c_byte(lt1802, 0xee, 0x01);
}


static void lt1802_i2c_disable(struct lt1802 *lt1802)
{
   write_i2c_byte(lt1802, 0xff, 0x80);
   write_i2c_byte(lt1802, 0xee, 0x00);
}


static void lt1802_block_erase(struct lt1802 *lt1802)
{
    write_i2c_byte(lt1802, 0x5a,0x04);
    write_i2c_byte(lt1802, 0x5a,0x00);
    write_i2c_byte(lt1802, 0x5b,0x00);
    write_i2c_byte(lt1802, 0x5c,0x00);
    write_i2c_byte(lt1802, 0x5d,0x00);
    write_i2c_byte(lt1802, 0x5a,0x01);
    write_i2c_byte(lt1802, 0x5a,0x00);
	msleep(500);
	
}

static void LT1802_Write_Enable(struct lt1802 *lt1802)
{
    write_i2c_byte(lt1802, 0xff,0x81);
    write_i2c_byte(lt1802, 0x08,0x2e);
    write_i2c_byte(lt1802, 0x08,0xee);    
    write_i2c_byte(lt1802, 0xff,0x80);
    write_i2c_byte(lt1802, 0x5a,0x04);
    write_i2c_byte(lt1802, 0x5a,0x00); 
}

static void lt1802_write_disable(struct lt1802 *lt1802)
{
	write_i2c_byte(lt1802, 0x5a,0x08);
    write_i2c_byte(lt1802, 0x5a,0x00);
	

}

static void lt1802_flash_to_fifo(struct lt1802 *lt1802, u32 addr)
{
	write_i2c_byte(lt1802, 0x5e, 0x5f);
	write_i2c_byte(lt1802, 0x5a, 0x20);
	write_i2c_byte(lt1802, 0x5a, 0x00);
	write_i2c_byte(lt1802, 0x5b, ((addr & 0xFF0000) >> 16));
	write_i2c_byte(lt1802, 0x5c, ((addr & 0xFF00) >> 8));
	write_i2c_byte(lt1802, 0x5d, (addr & 0xFF));
	write_i2c_byte(lt1802, 0x5a, 0x10);
	write_i2c_byte(lt1802, 0x5a, 0x00);
	
}

static int lt1802_write_data(struct lt1802 *lt1802, const u8 *pfile, u16 filesize, u32 startaddr)
{
    u32 page;
    u32 i;
    u32 num;
	u8 ret = 0;
    page = (filesize % LT1802_PAGE_SIZE) ? ((filesize / LT1802_PAGE_SIZE) + 1) : (filesize / LT1802_PAGE_SIZE);

    dev_info(lt1802->dev, "page = %u,filesize = %u\n", page, filesize);
    
    for(num=0; num < page; num++)
    {
		//wren enable
		LT1802_Write_Enable(lt1802);

		//i2c data to fifo
		write_i2c_byte(lt1802, 0x5e,0xdf);
		write_i2c_byte(lt1802, 0x5a,0x20);
		write_i2c_byte(lt1802, 0x5a,0x00);
		for(i=0; i < LT1802_PAGE_SIZE; i++)
		{
			 if((num*LT1802_PAGE_SIZE + i) < filesize){

					ret = write_i2c_byte(lt1802, 0x59, *(pfile + (num * LT1802_PAGE_SIZE + i)));
					if (ret < 0) { 
						 dev_err(lt1802->dev, "Error writing data at page %u, index %u\n", num, i);
						 return -1;
					 }

			 }else{

				 write_i2c_byte(lt1802, 0x59,0xFF);
			 }
		 }

		//fifo to flash
		 write_i2c_byte(lt1802, 0x5b,((startaddr & 0xFF0000) >> 16) );
		 write_i2c_byte(lt1802, 0x5c,((startaddr & 0xFF00) >> 8));
		 write_i2c_byte(lt1802, 0x5d,(startaddr & 0xFF));
		 write_i2c_byte(lt1802, 0x5a,0x10);
		 write_i2c_byte(lt1802, 0x5a,0x00);
		 udelay(200);

		 startaddr += LT1802_PAGE_SIZE;

	}
    
    
    return 0;

}

static int lt1802_write_crc(struct lt1802 *lt1802, const u8 *pfile, u32 startaddr)
{
	//wren enable
	LT1802_Write_Enable(lt1802);

	//i2c data to fifo
	write_i2c_byte(lt1802, 0x5e,0xc0); //1 byte
	write_i2c_byte(lt1802, 0x5a,0x20);
	write_i2c_byte(lt1802, 0x5a,0x00);
	write_i2c_byte(lt1802, 0x59, *pfile );

	//fifo to flash
	write_i2c_byte(lt1802, 0x5b,((startaddr & 0xFF0000) >> 16) );
	write_i2c_byte(lt1802, 0x5c,((startaddr & 0xFF00) >> 8));
	write_i2c_byte(lt1802, 0x5d,(startaddr & 0xFF));
	write_i2c_byte(lt1802, 0x5a,0x10);
	write_i2c_byte(lt1802, 0x5a,0x00);
	udelay(200);

	 return 0;

}

static int lt1802_check_data(struct lt1802 *lt1802, u32 filesize, u32 startaddr)
{
    u32 page, i, num, bytes_to_verify;
	u8 expected_data;
	u8 actual_data;

    page = (filesize % LT1802_PAGE_SIZE) ? ((filesize / LT1802_PAGE_SIZE) + 1) : (filesize / LT1802_PAGE_SIZE);

    for(num=0; num < page; num++)
    {
		lt1802_flash_to_fifo(lt1802, startaddr);
		if (num == page - 1 && (filesize % LT1802_PAGE_SIZE != 0))
            bytes_to_verify = filesize % LT1802_PAGE_SIZE;
        else
            bytes_to_verify = LT1802_PAGE_SIZE;
		
		for(i=0; i < bytes_to_verify; i++)
		{
			expected_data = fw->data[num * LT1802_PAGE_SIZE + i];
			actual_data = read_i2c_byte(lt1802, 0x5f);
			if(expected_data != actual_data)
			{
				dev_err(lt1802->dev, "burn Data verification error, stop verification:\n");
				dev_err(lt1802->dev, "error addr %08X\n", (startaddr + i));
				return -1;
			}
	
		 }

		 startaddr += LT1802_PAGE_SIZE;

	}
    
    return 0;

}

static void __maybe_unused lt1802_print_firmware_data(struct lt1802 *lt1802, const u8 *fw, u16 size)
{
	u32 i;
	u32 startaddr = 0;

	printk("Lontium_Firmware valid data:\n");
	
    for(i=0; i < size; i++)
    {
		if(i%16 == 0)
    	{
        	if (i > 0) {
               printk(KERN_CONT "\n");
            }
			printk("Lontium_Firmware %08X: ", startaddr + i);
    	}
		printk(KERN_CONT "%02x ", fw[i]);
	}
	printk("\n");

}

static void __maybe_unused lt1802_print_flash_data(struct lt1802 *lt1802)
{
	u32 page,num, i;
	u32 startaddr = 0;
	u32 total_printed = 0;
    page = (FW_24K_SIZE/LT1802_PAGE_SIZE);

	lt1802_config_parameter(lt1802);
	printk("Lontium_Flash All data:\n");
	
    for(num=0; num < page; num++)
    {
		lt1802_flash_to_fifo(lt1802, startaddr);

		for(i=0; i < LT1802_PAGE_SIZE; i++)
		{
			 if (total_printed % 16 == 0) {
                if (total_printed > 0) {
                    printk(KERN_CONT "\n");
                }
                printk("Lontium_Flash    %08X: ", startaddr + i);
            }
			printk(KERN_CONT "%02x ", read_i2c_byte(lt1802, 0x5f));
			total_printed++;
		 }
		 startaddr += LT1802_PAGE_SIZE;
	}
	printk("\n");
	lt1802_write_disable(lt1802);

}

static int lt1802_check_crc(struct lt1802 *lt1802, u32 startaddr)
{
	u8 ret;

	lt1802_flash_to_fifo(lt1802, startaddr);
	ret = read_i2c_byte(lt1802, 0x5f);
	if(Fw_Crc_Value != ret)
	{
		dev_info(lt1802->dev, "crc burning error.\n");
		return -1;
	}
	
    return 0;

}


static int lt1802_firmware_upgrade(struct lt1802 *lt1802)
{
    int ret;

    lt1802_config_parameter(lt1802);
    lt1802_block_erase(lt1802);

    //write data to flash
    ret = lt1802_write_data(lt1802, fw->data, fw->size, 0);
    if (ret < 0) {
		dev_err(lt1802->dev, "Failed to write firmware data: %d\n", ret);
	    return ret;
    }

    //write crc CRC  to 24KB-1 addr of flash
    ret = lt1802_write_crc(lt1802, &Fw_Crc_Value, FW_24K_SIZE - 1);
    if (ret < 0) {
		dev_err(lt1802->dev, "Failed to write CRC data: %d\n", ret);
	    return ret;
    }

	lt1802_write_disable(lt1802);
	dev_info(lt1802->dev, "write done.\n");
    
    return 0;
}


static int lt1802_prepare_firmware_data(struct lt1802 *lt1802)
{
    int ret;
	ret = request_firmware(&fw, FW_FILE, lt1802->dev);
    if (ret < 0) {
	  dev_err(lt1802->dev, "failed to load firmware: %d\n", ret);
	  return ret;
    }

	dev_info(lt1802->dev, "firmware loaded, size: %zu bytes\n",fw->size);
	if (fw->size > FW_24K_SIZE - 1) {
		dev_err(lt1802->dev, "firmware size exceeds 24KB limit\n");
		release_firmware(fw);
		return -1;
	}

    Fw_Crc_Value =calculate_crc(fw->data, fw->size);
	dev_info(lt1802->dev, "firmware data  crc=0x%02X\n", Fw_Crc_Value);

	return 0;
}


static int lt1802_upgrade_judgment(struct lt1802 *lt1802)
{
    u8 Read_Flash_Crc;
    u32 addr = 0x5FFF;  //The chip flash last byte addr of 24KB-1

    lt1802_config_parameter(lt1802);
	lt1802_flash_to_fifo(lt1802, addr);
    Read_Flash_Crc = read_i2c_byte(lt1802, 0x5f);

    dev_info(lt1802->dev, "read flash crc=0x%02X",Read_Flash_Crc);
    lt1802_write_disable(lt1802);
    if(Fw_Crc_Value != Read_Flash_Crc)
	{
	    return UPGRADE;

    }else{

	    return NOT_UPGRADE;
    }
   
}


static int lt1802_upgrade_result(struct lt1802 *lt1802)
{
    u8 ret;

	dev_info(lt1802->dev, "LT_firmware check start.\n");
	lt1802_config_parameter(lt1802);
    ret = lt1802_check_data(lt1802, fw->size, 0);
	if(ret)
		return ret;
	dev_info(lt1802->dev, "fw data check is success.\n");

	lt1802_config_parameter(lt1802);
	ret = lt1802_check_crc(lt1802, 0x5FFF);
	if(ret)
		return ret;
	dev_info(lt1802->dev, "crc data check is success.\n");
	
    lt1802_write_disable(lt1802);
	dev_info(lt1802->dev, "upgrade is success.\n");

	return 0;
	
}


static int lt1802_main(void *data)
{
	int ret;
	struct lt1802 *lt1802 = data;

	mutex_lock(&lt1802->ocm_lock);
	lt1802_power_on(lt1802);
	lt1802_reset(lt1802);
	msleep(500);
	lt1802_i2c_enable(lt1802);
	lt1802_chipid(lt1802);
	ret = lt1802_prepare_firmware_data(lt1802);
	if (ret < 0) {
		lt1802_i2c_disable(lt1802);
		mutex_unlock(&lt1802->ocm_lock);
		return ret;
	}
	ret = lt1802_upgrade_judgment(lt1802);
	if(ret == UPGRADE)
	{
		dev_info(lt1802->dev, "crc is different, need to upgrade the firmware");
		ret = lt1802_firmware_upgrade(lt1802);
		if(ret<0){
			dev_err(lt1802->dev, "upgrade failure");
			lt1802_i2c_disable(lt1802);
			mutex_unlock(&lt1802->ocm_lock);
			return ret;
		}else{
			lt1802_reset(lt1802);
			msleep(500);
			lt1802_upgrade_result(lt1802);
		}
		
	}else if(ret == NOT_UPGRADE){
		dev_info(lt1802->dev, "crc is same, not need update");
	}	
	dev_info(lt1802->dev, "current  version is:%012llx\n", lt1802_read_version(lt1802));

//only print fw data and flash data, enable when necessary

//	lt1802_print_firmware_data(lt1802,fw->data, fw->size);
//	lt1802_print_flash_data(lt1802);
	
	lt1802_i2c_disable(lt1802);
	lt1802_reset(lt1802);
	release_firmware(fw);
	mutex_unlock(&lt1802->ocm_lock);

	return 0;
}


static const struct regmap_range chip_ranges[] = {
	{ .range_min = 0, .range_max = 0xffff },
};

static const struct regmap_access_table chip_table = {
	.yes_ranges = chip_ranges,
	.n_yes_ranges = ARRAY_SIZE(chip_ranges),
};

static const struct regmap_config chip_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.volatile_table = &chip_table,
	.cache_type = REGCACHE_NONE,
};



static int chip_parse_dts(struct lt1802 *lt1802)
{

    lt1802->power_gpio=devm_gpiod_get_optional(lt1802->dev, "power", GPIOD_OUT_LOW);
	if (IS_ERR(lt1802->power_gpio)) {
        dev_err(lt1802->dev, "Failed to get power GPIO\n");
        return PTR_ERR(lt1802->power_gpio); 
    }
	
	lt1802->reset_gpio=devm_gpiod_get_optional(lt1802->dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(lt1802->reset_gpio)) {
        dev_err(lt1802->dev, "Failed to get reset GPIO\n");
        return PTR_ERR(lt1802->reset_gpio);  
    }

    // Additional GPIO pins can be added here if needed
	return 0;
}

static ssize_t firmware_upgrade_store(struct device *dev,
                struct device_attribute *attr,
                const char *buf,
                size_t count)
{
        struct lt1802 *lt1802 = dev_get_drvdata(dev);
        int ret = 0;

        if (!lt1802) {
                dev_err(dev, "lt1802 is NULL\n");
                return -EINVAL;
        }

	lt1802_i2c_enable(lt1802);
	ret = lt1802_prepare_firmware_data(lt1802);
	if (ret < 0) {
		lt1802_i2c_disable(lt1802);
		return ret;
	}
	ret = lt1802_firmware_upgrade(lt1802);
	lt1802_reset(lt1802);
	msleep(500);
	lt1802_upgrade_result(lt1802);
	lt1802_i2c_disable(lt1802);
	release_firmware(fw);

        return count;
}

static ssize_t firmware_upgrade_show(struct device *dev,
                struct device_attribute *attr, char *buf)
{
	struct lt1802 *lt1802 = dev_get_drvdata(dev);

	lt1802_i2c_enable(lt1802);
	lt1802->version = lt1802_read_version(lt1802); 
	lt1802_i2c_disable(lt1802);
	return scnprintf(buf, PAGE_SIZE, "\n0x%012llx\n", lt1802->version);
}

static DEVICE_ATTR_RW(firmware_upgrade);

static struct attribute *lt1802_sysfs_attrs[] = {

        &dev_attr_firmware_upgrade.attr,
        NULL,
};

static struct attribute_group lt1802_sysfs_attr_grp = {
        .attrs = lt1802_sysfs_attrs,
};



static int lt1802_sysfs_init(struct device *dev)
{
    int rc = 0;

    if (!dev) {
            dev_err(dev, "%s: Invalid params\n", __func__);
            return -EINVAL;
    }

    rc = sysfs_create_group(&dev->kobj, &lt1802_sysfs_attr_grp);
    if (rc)
            dev_err(dev,"%s: sysfs group creation failed %d\n", __func__, rc);

    return rc;
}

static void lt1802_sysfs_remove(struct device *dev)
{
    if (!dev) {
            dev_err(dev, "%s: Invalid params\n", __func__);
            return;
    }
    sysfs_remove_group(&dev->kobj, &lt1802_sysfs_attr_grp);
}

static int chip_probe(struct i2c_client *client)
{
	struct lt1802 *lt1802;
	int status;

	lt1802 = devm_kzalloc(&client->dev, sizeof(*lt1802), GFP_KERNEL);
	if (lt1802 == NULL)
		return -ENOMEM;
	
	lt1802->trans_i2c = client;
	lt1802->dev = &client->dev;
	
	lt1802->chip_regmap = devm_regmap_init_i2c(client, &chip_regmap_config);
	if (IS_ERR(lt1802->chip_regmap)) {
        dev_err(&client->dev, "failed to initialize regmap\n");
        return PTR_ERR(lt1802->chip_regmap);
    }
	
	status = chip_parse_dts(lt1802);				
	if (status) {
        dev_err(&client->dev, "failed to parse device tree: %d\n",status);
        return status;
    }
	
	i2c_set_clientdata(client, lt1802);
	mutex_init(&lt1802->ocm_lock);
	
	kthread_obj = kthread_run(lt1802_main, lt1802, "LT1802_kthread");
	if (IS_ERR(kthread_obj)) {
        dev_err(&client->dev, "failed to create kernel thread\n");
        return PTR_ERR(kthread_obj);
    }

	lt1802_sysfs_init(&client->dev); //manual upgrade init

	return 0;
}

static void chip_remove(struct i2c_client *client)
{ 
	struct lt1802 *lt1802 = i2c_get_clientdata(client);

    mutex_destroy(&lt1802->ocm_lock);
	lt1802_sysfs_remove(&client->dev); //manual upgrade remove
	dev_info(&client->dev, "driver removed\n");
}


static int chip_suspend(struct device *dev)
{
	struct lt1802 *lt1802 = dev_get_drvdata(dev);
	
    gpiod_set_value_cansleep(lt1802->reset_gpio,0);   
	dev_info(dev, "LT1802 Suspend\n");
    return 0;
}

static int chip_resume(struct device *dev)
{
	struct lt1802 *lt1802 = dev_get_drvdata(dev);
	
    gpiod_set_value_cansleep(lt1802->reset_gpio,1); 
	dev_info(dev, " LT1802 Resume\n");
    return 0;
}

static const struct dev_pm_ops chip_pm_ops = {
    .suspend = chip_suspend,
    .resume =  chip_resume,
};

static const struct i2c_device_id chip_ids[] = {
	{"lt1802", 0},
	{ }
};
MODULE_DEVICE_TABLE(i2c, chip_ids);


static const struct of_device_id chip_id_table[] = {
	{.compatible = "lontium,lt1802"},
	{ }
};
MODULE_DEVICE_TABLE(of, chip_id_table);


static struct i2c_driver chip_driver = {
	.driver = {
		.owner = THIS_MODULE,
		.name = "lt1802",
		.pm = &chip_pm_ops,
		.of_match_table = chip_id_table,

	},
	.probe    = chip_probe,
	.remove   = chip_remove,
	.id_table = chip_ids,
};


module_i2c_driver(chip_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("LT1802 driver");
MODULE_AUTHOR("Tony <syyang@lontium.com>");
MODULE_FIRMWARE(FW_FILE);
